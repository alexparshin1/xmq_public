jest.mock("./components/MessageWindow", () => ({
    errorWindow: jest.fn(() => Promise.resolve(false)),
    informationWindow: jest.fn(() => Promise.resolve(true))
}));

import ControlAPI from "./ControlAPI";
import {ALL_PERMISSIONS} from "./utils/permissions";

const KEY = "xmq.control.session";

beforeEach(() => {
    window.sessionStorage.clear();
    ControlAPI.token = "";
    ControlAPI.setupRequired = false;
    ControlAPI.permissions = new Set();
    jest.restoreAllMocks();
});

afterEach(() => {
    window.sessionStorage.clear();
});

test("signing in keeps the token, and signing out forgets it", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall")
        .mockResolvedValue({token: "abc123", permissions: ["read_state", "backup"], result: {success: true}});

    expect(await ControlAPI.login("admin", "secret")).toBe(true);
    expect(ControlAPI.connected()).toBe(true);
    expect(ControlAPI.hasPermission("read_state")).toBe(true);
    expect(ControlAPI.hasPermission("edit_config")).toBe(false);
    const saved = JSON.parse(window.sessionStorage.getItem(KEY));
    expect(saved.token).toBe("abc123");
    expect(saved.permissions).toEqual(["read_state", "backup"]);

    ControlAPI.logout();
    expect(ControlAPI.connected()).toBe(false);
    expect(ControlAPI.permissions.size).toBe(0);
    expect(window.sessionStorage.getItem(KEY)).toBeNull();
});

test("a stored session is restored when the interface loads", () => {
    window.sessionStorage.setItem(KEY, JSON.stringify({
        token: "saved", setupRequired: false, permissions: ALL_PERMISSIONS
    }));

    let restored;
    jest.isolateModules(() => {
        restored = require("./ControlAPI").default;
    });

    expect(restored.token).toBe("saved");
    expect(restored.connected()).toBe(true);
    expect(restored.hasPermission("edit_config")).toBe(true);
});

test("a refused call reports the server's reason, as a fault or as an envelope refusal", () => {
    // The fault shape SPTK emits for a request rejected before the service runs.
    expect(ControlAPI.apiError({error: "Permission denied: missing 'edit_config' for LimitsControl", status_code: 403, status_text: "Forbidden"}))
        .toBe("Permission denied: missing 'edit_config' for LimitsControl");
    expect(ControlAPI.apiError({error: "Invalid JSON", status_code: 406, status_text: "Not Acceptable"}))
        .toBe("Invalid JSON");
    // The envelope shape the service returns for an operation-level refusal.
    expect(ControlAPI.apiError({result: {success: false, description: "Unknown action"}}))
        .toBe("Unknown action");
    expect(ControlAPI.apiError({result: {success: true}})).toBeNull();
});

test("a session expiry signs out from the fault and the envelope alike", async () => {
    ControlAPI.token = "abc123";
    window.sessionStorage.setItem(KEY, JSON.stringify({token: "abc123", setupRequired: false, permissions: []}));

    // The JSON fault an authenticated call gets when the session is gone.
    const fault = {error: "Not authenticated", status_code: 401, status_text: "Unauthorized"};
    global.fetch = jest.fn().mockResolvedValue({
        ok: false,
        status: 401,
        json: () => Promise.resolve(fault)
    });

    const json = await ControlAPI.asyncMakeAPICall("ServerControl", {action: "status"});
    expect(json).toEqual(fault);
    expect(ControlAPI.connected()).toBe(false);
    expect(window.sessionStorage.getItem(KEY)).toBeNull();
    delete global.fetch;
});

test("isSessionExpired reads the reason from either shape", () => {
    expect(ControlAPI.isSessionExpired({error: "Not authenticated", status_code: 401})).toBe(true);
    expect(ControlAPI.isSessionExpired({error: "Session expired", status_code: 401})).toBe(true);
    expect(ControlAPI.isSessionExpired({result: {success: false, description: "Session expired"}})).toBe(true);
    expect(ControlAPI.isSessionExpired({result: {success: false, description: "Unknown action"}})).toBe(false);
    expect(ControlAPI.isSessionExpired(null)).toBe(false);
});

test("a failed login shows the reason and does not sign in", async () => {
    // Login answers with an HTTP 401 fault, not a 200 carrying result.success = false.
    jest.spyOn(ControlAPI, "asyncMakeAPICall")
        .mockResolvedValue({error: "Invalid username or password", status_code: 401, status_text: "Unauthorized"});

    expect(await ControlAPI.login("admin", "wrong")).toBe(false);
    expect(ControlAPI.token).toBe("");
});

test("a successful login keeps the token from the reply", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall")
        .mockResolvedValue({token: "fresh", permissions: ["read_state"], setup_required: false, result: {success: true}});

    expect(await ControlAPI.login("admin", "admin")).toBe(true);
    expect(ControlAPI.token).toBe("fresh");
});
