import React from "react";
import {act, fireEvent, render, screen, waitFor, within} from "@testing-library/react";
import userEvent from "@testing-library/user-event";
import InitialSetupScreen from "./InitialSetupScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow} from "../components/MessageWindow";

jest.mock("../components/HelpButton", () => () => null);
jest.mock("../components/MessageWindow", () => ({
    errorWindow: jest.fn(),
    confirmationWindow: jest.fn()
}));

const defaults = {
    node_name: "thinker10",
    node_host: "thinker10",
    mqtt_port: 1883,
    mqtt_ssl_port: 8883,
    web_service_port: 18883,
    persistence_mode: "persistent",
    redis_host: "theater",
    redis_port: 6379,
    redis_database: 0
};

beforeEach(() => {
    ControlAPI.setupRequired = true;
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, body) =>
        Promise.resolve(body.action === "get" ? {result: {success: true}, setup: defaults} : null));
});

afterEach(() => {
    jest.restoreAllMocks();
    jest.clearAllMocks();
    ControlAPI.setupRequired = false;
});

const fieldset = legend => screen.getByText(legend).closest("fieldset");

async function form() {
    const view = render(<InitialSetupScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    for (const name of ["admin_password", "admin_password_confirmation", "cluster_password", "cluster_password_confirmation"]) {
        fireEvent.change(view.container.querySelector(`input[name="${name}"]`), {
            target: {value: "Sunflower7!"}
        });
    }
    return view;
}

test.each(["admin_password", "admin_password_confirmation", "cluster_password", "cluster_password_confirmation"])(
    "%s can reveal and hide its value without submitting the form", async name => {
        const view = await form();
        const input = view.container.querySelector(`input[name="${name}"]`);
        const toggle = input.closest(".passwordInput").querySelector("button");
        expect(input).toHaveAttribute("type", "password");
        fireEvent.click(toggle);
        expect(input).toHaveAttribute("type", "text");
        expect(input).toHaveValue("Sunflower7!");
        fireEvent.click(toggle);
        expect(input).toHaveAttribute("type", "password");
        expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalledWith("InitialSetupControl",
            expect.objectContaining({action: "set"}));
    });

test("Node name uses the hostname supplied by the server", async () => {
    await form();
    expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10");
});

test("Enter in an input activates Submit and restart once", async () => {
    await form();
    act(() => userEvent.type(screen.getByLabelText("Repeat cluster password:"), "{enter}"));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl",
        expect.objectContaining({action: "set"})));
    expect(ControlAPI.asyncMakeAPICall.mock.calls.filter(([, body]) => body.action === "set")).toHaveLength(1);
});

test("Enter runs validation and repeated submit is ignored while busy", async () => {
    await form();
    const repeat = screen.getByLabelText("Repeat password:");
    fireEvent.change(repeat, {target: {value: "Mismatch7!"}});
    act(() => userEvent.type(repeat, "{enter}"));
    expect(errorWindow).toHaveBeenCalledWith(expect.stringContaining("administrator passwords do not match"));
    expect(ControlAPI.asyncMakeAPICall.mock.calls.filter(([, body]) => body.action === "set")).toHaveLength(0);
    fireEvent.change(repeat, {target: {value: "Sunflower7!"}});
    ControlAPI.asyncMakeAPICall.mockImplementation(() => new Promise(() => {}));
    act(() => userEvent.type(repeat, "{enter}"));
    expect(screen.getByRole("button", {name: /Checking connections/})).toBeDisabled();
    fireEvent.submit(repeat.closest("form"));
    expect(ControlAPI.asyncMakeAPICall.mock.calls.filter(([, body]) => body.action === "set")).toHaveLength(1);
});

test.each(["redis_host", "redis_port"])("leaving %s checks the current address and database on the server", async field => {
    const view = await form();
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: true}});
    const persistence = fieldset("Persistence Database");
    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.change(within(persistence).getByLabelText("Database port:"), {target: {value: "6380"}});
    fireEvent.blur(view.container.querySelector(`input[name="${field}"]`));
    // The database is part of what is checked, so the reply names it: the form has a database
    // field, and "reachable" without it would leave which database was proved open.
    await waitFor(() => expect(screen.getByRole("status")).toHaveTextContent("Redis at theater:6380/0 is reachable."));
    expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl", {
        action: "check-redis", redis_host: "theater", redis_port: 6380, redis_database: 0, redis_username: "", redis_password: ""
    }, true);
});

test("a failed Redis check is shown beside the fields and old replies are ignored", async () => {
    await form();
    let resolve;
    ControlAPI.asyncMakeAPICall.mockImplementation(() => new Promise(done => { resolve = done; }));
    const host = within(fieldset("Persistence Database")).getByLabelText("Database host:");
    fireEvent.change(host, {target: {value: "old-host"}});
    fireEvent.blur(host);
    fireEvent.change(host, {target: {value: "new-host"}});
    await act(async () => resolve({result: {success: true}}));
    expect(screen.queryByRole("status")).not.toBeInTheDocument();
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: false, description: "Redis cannot be reached"}});
    fireEvent.blur(host);
    await waitFor(() => expect(screen.getByRole("alert")).toHaveTextContent("Redis cannot be reached"));
});

test("empty host skips the Redis check and an invalid port is rejected locally", async () => {
    await form();
    ControlAPI.asyncMakeAPICall.mockClear();
    const persistence = fieldset("Persistence Database");
    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: ""}});
    fireEvent.blur(within(persistence).getByLabelText("Database host:"));
    expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalled();
    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.change(within(persistence).getByLabelText("Database port:"), {target: {value: "70000"}});
    fireEvent.blur(within(persistence).getByLabelText("Database port:"));
    expect(screen.getByRole("alert")).toHaveTextContent("between 1 and 65535");
    expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalled();
});

test("Redis credentials are used for connection checks and included in setup", async () => {
    await form();
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: true}});
    const persistence = fieldset("Persistence Database");
    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.change(within(persistence).getByLabelText("Database user:"), {target: {value: "cache-user"}});
    fireEvent.change(within(persistence).getByLabelText("Database password:"), {target: {value: "Redis-Secret7!"}});
    fireEvent.blur(within(persistence).getByLabelText("Database password:"));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl", {
        action: "check-redis", redis_host: "theater", redis_port: 6379, redis_database: 0, redis_username: "cache-user", redis_password: "Redis-Secret7!"
    }, true));
    ControlAPI.asyncMakeAPICall.mockResolvedValue(null);
    fireEvent.click(screen.getByRole("button", {name: "Submit and restart"}));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl", {
        action: "set", setup: expect.objectContaining({redis_username: "cache-user", redis_password: "Redis-Secret7!"})
    }));
});

test.each(["admin", "cluster"])("%s confirmation checks on blur and clears when corrected", async account => {
    const view = await form();
    const repeat = view.container.querySelector(`input[name="${account}_password_confirmation"]`);
    const password = view.container.querySelector(`input[name="${account}_password"]`);
    fireEvent.change(repeat, {target: {value: "Different7!"}});
    expect(screen.queryByRole("alert")).not.toBeInTheDocument();
    fireEvent.blur(repeat);
    expect(screen.getByRole("alert")).toHaveTextContent(/passwords do not match/);
    expect(repeat).toHaveAttribute("aria-invalid", "true");
    fireEvent.change(repeat, {target: {value: "Sunflower7!"}});
    expect(screen.queryByRole("alert")).not.toBeInTheDocument();
    expect(repeat).toHaveAttribute("aria-invalid", "false");
    fireEvent.change(password, {target: {value: "Changed7!"}});
    expect(screen.getByRole("alert")).toHaveTextContent(/passwords do not match/);
    fireEvent.change(repeat, {target: {value: "Changed7!"}});
    fireEvent.blur(repeat);
    expect(screen.queryByRole("alert")).not.toBeInTheDocument();
});

test("local SQLite keeps the default database name and sends no shared URI", async () => {
    await form();
    expect(screen.getByLabelText("Database name")).toHaveValue("xmq");
    expect(screen.getByLabelText("Database hostname")).toBeDisabled();
    fireEvent.click(screen.getByText("Submit and restart"));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl", {
        action: "set", setup: expect.objectContaining({database_uri: "", cluster_password: "Sunflower7!"})
    }));
});

test.each(["", "Different-Secret1"])("refuses an empty or mismatched cluster password: %s", async (password) => {
    await form();
    fireEvent.change(screen.getByLabelText("Cluster password:"), {target: {value: password}});
    fireEvent.click(screen.getByText("Submit and restart"));
    expect(errorWindow).toHaveBeenCalledWith(expect.stringMatching(/cluster password/));
    expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalledWith("InitialSetupControl",
        expect.objectContaining({action: "set"}));
});

test.each(["postgresql", "mysql"])("builds the %s URI with escaped credentials", async (type) => {
    const view = await form();
    fireEvent.change(screen.getByLabelText("Database server type"), {target: {value: type}});
    fireEvent.change(screen.getByLabelText("Database hostname"), {target: {value: "theater:5433"}});
    const accounts = fieldset("Accounts Database");
    fireEvent.change(within(accounts).getByLabelText("Database user:"), {target: {value: "xmq@team"}});
    fireEvent.change(within(accounts).getByLabelText("Database password:"), {target: {value: "s:e/cr@t"}});
    fireEvent.change(within(fieldset("Persistence Database")).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.click(screen.getByText("Submit and restart"));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl", {
        action: "set", setup: expect.objectContaining({
            database_uri: `${type}://xmq%40team:s%3Ae%2Fcr%40t@theater:5433/xmq`
        })
    }));
});

test("a shared user database requires persistence before submitting", async () => {
    await form();
    fireEvent.change(screen.getByLabelText("Database server type"), {target: {value: "postgresql"}});
    fireEvent.change(screen.getByLabelText("Database hostname"), {target: {value: "theater"}});
    fireEvent.change(within(fieldset("Persistence Database")).getByLabelText("Database host:"), {target: {value: ""}});
    fireEvent.click(screen.getByText("Submit and restart"));
    expect(errorWindow).toHaveBeenCalledWith(expect.stringContaining("Enter the database host"));
    expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalledWith("InitialSetupControl",
        expect.objectContaining({action: "set"}));
});

test.each(["postgresql", "mysql"])("%s connection failure keeps the setup form editable", async type => {
    await form();
    fireEvent.change(screen.getByLabelText("Database server type"), {target: {value: type}});
    fireEvent.change(screen.getByLabelText("Database hostname"), {target: {value: "db-host:5433"}});
    fireEvent.change(within(fieldset("Accounts Database")).getByLabelText("Database password:"), {target: {value: "Db-Secret7!"}});
    fireEvent.change(within(fieldset("Persistence Database")).getByLabelText("Database host:"), {target: {value: "theater"}});
    let complete;
    ControlAPI.asyncMakeAPICall.mockImplementation(() => new Promise(resolve => { complete = resolve; }));
    fireEvent.click(screen.getByText("Submit and restart"));
    expect(screen.getByRole("button", {name: /Checking connections/})).toBeDisabled();
    await act(async () => complete({result: {success: false, description: "Database connection refused"}}));
    expect(errorWindow).toHaveBeenCalledWith("The configuration was not replaced: Database connection refused");
    expect(screen.getByRole("button", {name: "Submit and restart"})).toBeEnabled();
    expect(screen.getByLabelText("Database hostname")).toHaveValue("db-host:5433");
    expect(within(fieldset("Accounts Database")).getByLabelText("Database password:")).toHaveValue("Db-Secret7!");
});

test("splits a configured template URI into the connection fields", async () => {
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: true}, setup: {
        ...defaults, database_uri: "postgresql://xmq:s%40cret@theater:5433/accounts"
    }});
    await form();
    expect(screen.getByLabelText("Database server type")).toHaveValue("postgresql");
    expect(screen.getByLabelText("Database hostname")).toHaveValue("theater:5433");
    expect(screen.getByLabelText("Database name")).toHaveValue("accounts");
    const accounts = fieldset("Accounts Database");
    expect(within(accounts).getByLabelText("Database user:")).toHaveValue("xmq");
    expect(within(accounts).getByLabelText("Database password:")).toHaveValue("s@cret");
});

test("Persistence Database is last, Persistence mode is first, and none hides database settings", async () => {
    await form();
    const persistence = fieldset("Persistence Database");
    const legends = Array.from(document.querySelectorAll("fieldset > legend")).map(legend => legend.textContent);
    expect(legends[legends.length - 1]).toBe("Persistence Database");
    const labels = Array.from(persistence.querySelectorAll("label")).map(label => label.textContent);
    expect(labels[0]).toBe("Persistence mode:");
    fireEvent.change(within(persistence).getByLabelText("Persistence mode:"), {target: {value: "none"}});
    expect(within(persistence).queryByLabelText("Database Type:")).not.toBeInTheDocument();
    expect(within(persistence).queryByLabelText("Database host:")).not.toBeInTheDocument();
    expect(within(persistence).getByLabelText("Persistence mode:")).toHaveValue("none");
});

test("Database name validates by selected type and durable restricts the type to Redis", async () => {
    await form();
    const persistence = fieldset("Persistence Database");
    expect(within(persistence).getByLabelText("Database name:")).toHaveValue("0");

    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "16"}});
    fireEvent.click(screen.getByText("Submit and restart"));
    expect(errorWindow).toHaveBeenCalledWith(expect.stringContaining("between 0 and 15"));
    expect(ControlAPI.asyncMakeAPICall).not.toHaveBeenCalledWith("InitialSetupControl",
        expect.objectContaining({action: "set"}));

    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "xmq_state"}});
    fireEvent.change(within(persistence).getByLabelText("Database Type:"), {target: {value: "postgresql"}});
    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "bad-name"}});
    fireEvent.click(screen.getByText("Submit and restart"));
    expect(errorWindow).toHaveBeenCalledWith(expect.stringContaining("letters, digits and underscores"));

    fireEvent.change(within(persistence).getByLabelText("Persistence mode:"), {target: {value: "durable"}});
    const type = within(persistence).getByLabelText("Database Type:");
    expect(Array.from(type.options).map(option => option.value)).toEqual(["redis"]);
});

test("submits a PostgreSQL persistence URI from Initial Setup", async () => {
    await form();
    const persistence = fieldset("Persistence Database");
    fireEvent.change(within(persistence).getByLabelText("Database Type:"), {target: {value: "postgresql"}});
    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.change(within(persistence).getByLabelText("Database port:"), {target: {value: "5433"}});
    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "xmq_state"}});
    fireEvent.change(within(persistence).getByLabelText("Database user:"), {target: {value: "xmq"}});
    fireEvent.change(within(persistence).getByLabelText("Database password:"), {target: {value: "s:e/cret"}});
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: true}, setup: defaults, service_restart_required: true});
    fireEvent.click(screen.getByText("Submit and restart"));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("InitialSetupControl", {
        action: "set", setup: expect.objectContaining({
            persistence_mode: "persistent",
            persistence_database_type: "postgresql",
            persistence_database: "xmq_state",
            redis_host: "theater",
            redis_port: 5433,
            redis_username: "xmq",
            redis_password: "s:e/cret"
        })
    }));
});
