import {errorWindow, informationWindow} from "./components/MessageWindow";
import {hasPermission} from "./utils/permissions";

/**
 * The session survives a page reload. A browser refresh throws away every JS variable, so a token
 * held only in a static field made the interface sign out on each Ctrl+F5 - and the API calls a
 * page makes immediately afterwards were then answered with "Not authenticated".
 *
 * Session storage rather than local storage: the next reload of this tab finds the token, but
 * closing the tab ends the session. A bearer token in web storage is readable by any script on
 * the page, so the shorter lifetime is worth more than the convenience of surviving a restart.
 */
const SESSION_KEY = "xmq.control.session";

function storedSession() {
    try {
        if (typeof window === "undefined" || !window.sessionStorage) {
            return {};
        }
        return JSON.parse(window.sessionStorage.getItem(SESSION_KEY) || "{}") || {};
    }
    catch (error) {
        return {};
    }
}

function saveSession(token, setupRequired, permissions) {
    try {
        if (typeof window !== "undefined" && window.sessionStorage) {
            window.sessionStorage.setItem(SESSION_KEY, JSON.stringify({
                token, setupRequired, permissions: Array.from(permissions || [])
            }));
        }
    }
    catch (error) {
        // Storage can be disabled or full. Signing in still works for as long as the page lives.
    }
}

function forgetSession() {
    try {
        if (typeof window !== "undefined" && window.sessionStorage) {
            window.sessionStorage.removeItem(SESSION_KEY);
        }
    }
    catch (error) {
        // Nothing to do: the in-memory token is cleared either way.
    }
}

export default class ControlAPI {

    static token = storedSession().token || "";

    /**
     * Where the control API lives.
     *
     * The interface is served by the very server it configures, so the page's own origin is the
     * right target - and the only one that is right when the page is opened on another host. A
     * fixed "localhost" sends every call to whichever server runs on the machine holding the
     * browser, so opening http://other-host:18883 shows, and edits, the local server instead.
     *
     * The exception is the development server (npm start, port 3000), which serves the page but
     * not the API; there the API is taken to be on the same host at the default service port.
     */
    static serviceURL = ControlAPI.defaultHost() + ":" + ControlAPI.defaultPort();

    /**
     * How long a call may take before it is abandoned.
     *
     * Long enough for the slowest thing the interface asks for - a start that restores sessions
     * from Redis can take seconds - and short enough that a request which was never going to be
     * answered does not leave a control waiting for ever. The value is a bound, not an expectation:
     * an ordinary call answers in milliseconds.
     */
    static requestTimeoutMs = 30000;

    /**
     * Scheme and host the interface was served from, e.g. "https://broker.example".
     *
     * The development server (npm start, port 3000) serves the page over plain HTTP but is not
     * the API, so its scheme says nothing about the server's: the API is reached over HTTPS,
     * which is what the server serves unless it has been configured otherwise.
     *
     * @return {string} scheme and host part of the default service URL.
     */
    static defaultHost() {
        const scheme = window.location.port === "3000" ? "https:" : window.location.protocol;
        return scheme + "//" + (window.location.hostname || "localhost");
    }

    /**
     * Port the control API is expected on: the one this page came from. The development server
     * (npm start, port 3000) serves the page but not the API, so there the default port is used.
     * @return {number|string} port of the default service URL.
     */
    static defaultPort() {
        const port = window.location.port;
        return (!port || port === "3000") ? 18883 : port;
    }
    /**
     * The address this interface would have on another port, or under another scheme.
     *
     * Built from the address the page was opened at, not from a host name the server reports: the
     * browser reached this machine somehow - a name, an address, a tunnel - and that is the route
     * that will still work on the new port.
     *
     * @param {number|string} port  Port the interface has moved to.
     * @param {?string} scheme      "https:" or "http:", or omitted to keep the current one.
     * @return {string} address to send the browser to.
     */
    static interfaceUrl(port, scheme = null) {
        return (scheme || window.location.protocol) + "//" +
               window.location.hostname + ":" + port + "/";
    }

    /**
     * The interface's address, spelled so the browser has to open a new connection to reach it.
     *
     * Setup issues the interface a new certificate. A browser goes on using the connections it
     * already has, which were established under the old one, so the page that follows the setup
     * loads without the new certificate ever being shown - and then the extra connections that
     * page opens do present it, are refused, and fail with no response at all. What that looks
     * like is a Dashboard sitting at "Checking..." while the server is perfectly well.
     *
     * Connections are pooled per host *string*, so the two spellings of the loopback address are
     * two separate pools: going to the other one is certain to need a new connection, which
     * presents the new certificate where a browser will ask about it. Both spellings are on the
     * certificate, so nothing is mismatched.
     *
     * Any other host is left as it is. It means the interface was reached from another machine,
     * which is not the first-run path, and its name is not ours to rewrite.
     *
     * @param {number|string} port  Port the interface is on.
     * @return {string} address to send the browser to.
     */
    static freshInterfaceUrl(port) {
        const otherSpelling = {"127.0.0.1": "localhost", "localhost": "127.0.0.1"};
        const host = otherSpelling[window.location.hostname] || window.location.hostname;
        return window.location.protocol + "//" + host + ":" + port + "/";
    }

    /**
     * Everything that needs to react to signing in or out.
     *
     * A list rather than a single callback: the menu and the route guard both listen, and with one
     * slot the second registration would quietly displace the first - leaving a menu that never
     * updates, or pages that stay open after the session ends.
     */
    static connectedListeners = [];

    /**
     * Registers a listener for connection-state changes.
     * @param {function(boolean)} onConnectedChanged  Called with the new connected state.
     * @return {function()} unsubscribes the listener; call it when the component unmounts.
     */
    static setOnConnectedChange(onConnectedChanged) {
        ControlAPI.connectedListeners.push(onConnectedChanged);
        return () => {
            ControlAPI.connectedListeners =
                ControlAPI.connectedListeners.filter(listener => listener !== onConnectedChanged);
        };
    }

    static onConnectedChanged(isConnected) {
        ControlAPI.connectedListeners.forEach(listener => listener(isConnected));
    }

    static connected() {
        return ControlAPI.token !== "";
    }

    /**
     * Whether the server has still to be set up, as the last sign-in reported.
     *
     * True on a server whose administrator account has no password yet - a fresh installation.
     * The server admits the administrator without one while that lasts, and answers on the
     * loopback address alone, so setting a password is the one thing worth doing next.
     */
    static setupRequired = storedSession().setupRequired === true;

    /**
     * Administrative permissions the signed-in account has, as a Set of names.
     *
     * Filled from the Login reply and restored with the token. The interface uses it to hide
     * pages and controls the account may not use; the server enforces every operation anyway.
     */
    static permissions = new Set(storedSession().permissions || []);

    /// Whether the session has the named permission.
    static hasPermission(permission) {
        return hasPermission(ControlAPI.permissions, permission);
    }

    /**
     * Version of the server this interface is talking to.
     *
     * Empty until the server has said so. The page header used to carry a version written into
     * the interface itself, which is a different thing and was wrong the moment either side moved:
     * the interface can be newer or older than the server it is pointed at, and only the server
     * knows what the server is.
     */
    static serverVersion = "";

    static versionListeners = [];

    /**
     * Registers a listener for the server version becoming known.
     * @param {function(string)} onVersionChanged Called with the version.
     * @return {function()} unsubscribes the listener.
     */
    static setOnServerVersionChange(onVersionChanged) {
        ControlAPI.versionListeners.push(onVersionChanged);
        return () => {
            ControlAPI.versionListeners =
                ControlAPI.versionListeners.filter(listener => listener !== onVersionChanged);
        };
    }

    static setServerVersion(version) {
        if (!version || version === ControlAPI.serverVersion) {
            return;
        }
        ControlAPI.serverVersion = version;
        ControlAPI.versionListeners.forEach(listener => listener(version));
    }

    /**
     * Recognises a reply that means the session is no longer valid.
     *
     * The token expires on the server, and nothing tells the page when that moment arrives - it
     * finds out by being refused. Until it does, the interface looks signed in while every call
     * fails.
     * @param {?Object} result  Reply from asyncMakeAPICall.
     * @return {boolean} true if the reply says the session is gone.
     */
    static isSessionExpired(result) {
        if (!result) {
            return false;
        }
        // Two shapes carry the reason: the JSON fault SPTK emits for an unhandled failure
        // (error, status_code, status_text) and the envelope result.success=false the service
        // returns for an operation-level refusal. Either one can carry a session expiry.
        const reason = result.error || result.error_description ||
                       (result.result && !result.result.success ? result.result.description : null);
        if (!reason) {
            return false;
        }
        return /not authenticated|session expired/i.test(reason);
    }

    /**
     * Performs an API call to the specified `apiMethod` with the given `content` object.
     * @param {string} apiMethod - The name of the API call to make
     * @param {Object} content - The JSON object to pass as the body of the request
     * @return {Promise<Object|Error>} A promise that resolves to the JSON response
     *  from the API, or rejects with an error if the call fails
     */
    static async asyncMakeAPICall(apiMethod, content, quiet = false) {
        // A call has to be able to end. fetch() has no timeout of its own, and a request that is
        // neither answered nor refused - a half-open connection to a broker that was restarted, a
        // browser still holding a certificate the server no longer presents - kept the promise
        // alive for ever. Every caller that shows a "working" state while it waits was then stuck
        // in it, and a page whose control was waiting for a call that never ends ignores the next
        // click with nothing to say for itself.
        const controller = new AbortController();
        const deadline = setTimeout(() => controller.abort(), ControlAPI.requestTimeoutMs);
        try {
            let headers = {'Content-Type': 'application/json'};
            if (ControlAPI.connected()) {
                headers['Authorization'] = 'Bearer ' + ControlAPI.token;
            }
            // No catch on the fetch itself. The one that used to be here read err.response.data,
            // and a network failure has no "response" - so reading it threw a TypeError of its
            // own, which is what arrived below instead of the real reason. The failure is handled
            // in one place, where the reason is still intact.
            const response = await fetch(this.serviceURL + '/' + apiMethod,
                {
                    body: JSON.stringify(content),
                    headers: headers,
                    method: 'POST',
                    mode: 'cors',
                    signal: controller.signal
                });
            const json = await response.json();
            // Noticed here rather than in each screen: any refused call is proof the session has
            // ended, and signing out from one place keeps the menu and the open page in step.
            if (ControlAPI.connected() && ControlAPI.isSessionExpired(json)) {
                ControlAPI.logout();
            }
            return json;
        } catch (error) {
            console.log(apiMethod + " failed: " + error);
            if (!quiet) {
                // What is actually known: this call did not get through. Whether the broker is
                // running is a different question, answered on the Dashboard and not here - and
                // saying it is offline when the request simply did not arrive sends people
                // looking for a fault in the server that is not there.
                errorWindow("The XMQ interface did not answer the request.");
            }
            return null;
        } finally {
            clearTimeout(deadline);
        }
    }

    /**
     * Describes what went wrong with an API reply, or returns null when it succeeded.
     *
     * Replies come back in three shapes. A request the service handled and refused carries
     * result.success = false with a description. A request rejected before that - malformed
     * JSON, a schema conversion failure, a missing or invalid token, a missing permission,
     * an unknown operation - carries a JSON fault (error, status_code, status_text) and no
     * result at all, so reading result.result.success on one of those throws instead of
     * reporting the reason. The legacy error_code/error_description envelope is kept for
     * compatibility with servers that do not emit the fault shape.
     *
     * @param {Object} result   Reply from asyncMakeAPICall.
     * @return {?string} the reason, or null if the call succeeded.
     */
    static apiError(result) {
        // A session that ended is handled once, in asyncMakeAPICall: it signs out, and the route
        // guard moves the browser to the login page. Reporting it here as a form error as well
        // would put a "Not authenticated" dialog over a page that is already going away.
        if (ControlAPI.isSessionExpired(result)) {
            return null;
        }
        if (result.error) {
            return result.error;
        }
        if (result.error_description) {
            return result.error_description;
        }
        if (!result.result) {
            return "Malformed reply from the server";
        }
        return result.result.success ? null : (result.result.description || "Unknown error");
    }

    /**
     * Signs in.
     * @return {Promise<boolean>} whether the sign-in succeeded, so the caller can move on.
     */
    static login(username, password) {
        return ControlAPI.asyncMakeAPICall("Login", {"username": username, "password": password})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Login failed: " + error);
                    return false;
                }
                ControlAPI.token = result.token;
                ControlAPI.setupRequired = result.setup_required === true;
                ControlAPI.permissions = new Set(Array.isArray(result.permissions)
                    ? result.permissions : []);
                saveSession(ControlAPI.token, ControlAPI.setupRequired, ControlAPI.permissions);
                ControlAPI.onConnectedChanged(true);
                return true;
            });
    }

    static logout() {
        ControlAPI.token = "";
        ControlAPI.setupRequired = false;
        ControlAPI.permissions = new Set();
        forgetSession();
        ControlAPI.onConnectedChanged(false);
    }

    static setPersistence(persistence) {
        ControlAPI.asyncMakeAPICall("PersistenceControl", {action: "set", persistence: persistence})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't change the persistence settings: " + error);
                    return false;
                }
                informationWindow("Persistence parameters changed, please restart XMQ to take effect");
                return true;
            });
    }

    static installKeys(keys) {
        ControlAPI.asyncMakeAPICall("SSLKeysControl", {action: "set", keys: keys})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't install the keys: " + error);
                    return false;
                }
                return true;
            });
    }
}
