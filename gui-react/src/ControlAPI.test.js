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
