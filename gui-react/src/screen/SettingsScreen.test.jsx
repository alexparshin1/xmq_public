import React from "react";
import {act, fireEvent, render, screen, waitFor, within} from "@testing-library/react";
import SettingsScreen from "./SettingsScreen";
import ControlAPI from "../ControlAPI";
import {confirmationWindow} from "../components/MessageWindow";
import MainMenu from "../components/MainMenu";
import {ALL_PERMISSIONS} from "../utils/permissions";
import {MemoryRouter} from "react-router-dom";

jest.mock("../components/MessageWindow", () => ({confirmationWindow: jest.fn()}));
const settings = {node_name: "thinker10", node_host: "thinker10", mqtt_port: 1883, mqtt_ssl_port: 8883,
    web_service_port: 18883, redis_uri: "redis://cache:*****@theater:6379", database_uri: "postgresql://xmq:*****@theater:5432/xmq",
    cluster_enabled: false, clean_start: false};
beforeEach(() => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => Promise.resolve(
        request.action === "get" ? {result: {success: true}, settings, pending: false, message: ""}
            : {result: {success: true}, settings, pending: request.action === "set", message: "Connections verified."}));
    confirmationWindow.mockResolvedValue(true);
});
afterEach(() => { jest.restoreAllMocks(); jest.clearAllMocks(); ControlAPI.permissions = new Set(); });
const fieldset = legend => screen.getByText(legend).closest("fieldset");

test("loads existing values, retains password masks, and tests without saving", async () => {
    const view = render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    expect(within(fieldset("Persistence Database")).getByLabelText("Database password:")).toHaveValue("*****");
    expect(within(fieldset("User Database")).getByLabelText("Database password:")).toHaveValue("*****");
    fireEvent.click(screen.getByRole("button", {name: "Test connections"}));
    await screen.findByText("Connections verified.");
    expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("SettingsControl", {action: "test", settings: expect.objectContaining({
        // The server may return a URI without a database, which means database 0; the form shows
        // the database in its own field and submits it back explicitly.
        persistence_mode: "persistent", redis_uri: "redis://cache:*****@theater:6379/0", database_uri: settings.database_uri
    })});
    expect(confirmationWindow).not.toHaveBeenCalled();
    expect(ControlAPI.asyncMakeAPICall.mock.calls.some(([, body]) => body.action === "set")).toBe(false);
    view.unmount();
});

test("Settings follows Initial Setup in the configuration menu", () => {
    jest.spyOn(ControlAPI, "connected").mockReturnValue(true);
    ControlAPI.permissions = new Set(ALL_PERMISSIONS);
    render(<MemoryRouter><MainMenu/></MemoryRouter>);
    // The configuration group is opened from its header; the menu shows the group holding the
    // current page, and the test starts on the home page.
    fireEvent.click(screen.getByRole("button", {name: "Configuration"}));
    const links = screen.getAllByRole("link");
    const at = links.findIndex(link => link.textContent === "Initial Setup");
    expect(at).toBeGreaterThanOrEqual(0);
    expect(links[at + 1]).toHaveTextContent("Settings");
    expect(links[at + 1]).toHaveAttribute("href", "/settings");
});

test("a database password change is encoded and submitted without resetting users", async () => {
    const view = render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    fireEvent.change(within(fieldset("User Database")).getByLabelText("Database password:"), {target: {value: "New:s@cret7!"}});
    fireEvent.click(screen.getByRole("button", {name: "Save and restart MQTT"}));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("SettingsControl", {
        action: "set", settings: expect.objectContaining({database_uri: "postgresql://xmq:New%3As%40cret7!@theater:5432/xmq"})
    }));
    expect(ControlAPI.asyncMakeAPICall.mock.calls.some(([method]) => method === "InitialSetupControl")).toBe(false);
    view.unmount();
});

test("failed connection checks leave the edited form available", async () => {
    render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: false, description: "Database connection refused"}});
    fireEvent.click(screen.getByRole("button", {name: "Save and restart MQTT"}));
    await waitFor(() => expect(screen.getByRole("alert")).toHaveTextContent("Database connection refused"));
    expect(within(fieldset("User Database")).getByLabelText("Database host:")).toHaveValue("theater");
    expect(screen.getByRole("button", {name: "Save and restart MQTT"})).toBeEnabled();
});

test("cancelling a save sends no update and Clean start is named in confirmation", async () => {
    ControlAPI.asyncMakeAPICall.mockResolvedValue({result: {success: true}, settings: {...settings, clean_start: true}});
    render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    confirmationWindow.mockResolvedValue(false);
    fireEvent.click(screen.getByRole("button", {name: "Save and restart MQTT"}));
    await act(async () => {});
    expect(confirmationWindow).toHaveBeenCalledWith(expect.stringContaining("Clean start is enabled"));
    expect(ControlAPI.asyncMakeAPICall.mock.calls.some(([, body]) => body.action === "set")).toBe(false);
});

test("Persistence Database is the last group and Database validates by selected type", async () => {
    render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    const legends = Array.from(document.querySelectorAll("fieldset > legend")).map(legend => legend.textContent);
    expect(legends[legends.length - 1]).toBe("Persistence Database");
    const persistence = fieldset("Persistence Database");
    expect(within(persistence).getByLabelText("Database name:")).toHaveValue("0");

    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "16"}});
    fireEvent.click(screen.getByRole("button", {name: "Test connections"}));
    expect(screen.getByRole("alert")).toHaveTextContent("between 0 and 15");
    expect(ControlAPI.asyncMakeAPICall.mock.calls.some(([, body]) => body.action === "test")).toBe(false);

    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "15"}});
    fireEvent.change(within(persistence).getByLabelText("Database Type:"), {target: {value: "postgresql"}});
    expect(within(persistence).getByLabelText("Database name:")).toHaveValue("xmq");
    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "bad-name"}});
    fireEvent.click(screen.getByRole("button", {name: "Test connections"}));
    expect(screen.getByRole("alert")).toHaveTextContent("letters, digits and underscores");
});

test("submits a PostgreSQL persistence URI from the generic Persistence Database group", async () => {
    render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    const persistence = fieldset("Persistence Database");
    fireEvent.change(within(persistence).getByLabelText("Database Type:"), {target: {value: "postgresql"}});
    fireEvent.change(within(persistence).getByLabelText("Database host:"), {target: {value: "theater"}});
    fireEvent.change(within(persistence).getByLabelText("Database port:"), {target: {value: "5433"}});
    fireEvent.change(within(persistence).getByLabelText("Database name:"), {target: {value: "xmq_state"}});
    fireEvent.change(within(persistence).getByLabelText("Database user:"), {target: {value: "xmq"}});
    fireEvent.change(within(persistence).getByLabelText("Database password:"), {target: {value: "s:e/cret"}});
    fireEvent.click(screen.getByRole("button", {name: "Test connections"}));
    await screen.findByText("Connections verified.");
    expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("SettingsControl", {action: "test", settings: expect.objectContaining({
        persistence_mode: "persistent",
        redis_uri: "postgresql://xmq:s%3Ae%2Fcret@theater:5433/xmq_state"
    })});
});

test("Persistence mode is first in the group and none hides the database settings", async () => {
    render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    const persistence = fieldset("Persistence Database");
    const labels = Array.from(persistence.querySelectorAll("label")).map(label => label.textContent);
    expect(labels[0]).toBe("Persistence mode:");
    expect(within(persistence).getByLabelText("Database Type:")).toBeInTheDocument();
    fireEvent.change(within(persistence).getByLabelText("Persistence mode:"), {target: {value: "none"}});
    expect(within(persistence).queryByLabelText("Database Type:")).not.toBeInTheDocument();
    expect(within(persistence).queryByLabelText("Database host:")).not.toBeInTheDocument();
    expect(within(persistence).getByLabelText("Persistence mode:")).toHaveValue("none");
});

test("Durable mode restricts the type to Redis and submits persistence_mode", async () => {
    render(<SettingsScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Node name:")).toHaveValue("thinker10"));
    const persistence = fieldset("Persistence Database");
    fireEvent.change(within(persistence).getByLabelText("Persistence mode:"), {target: {value: "durable"}});
    const type = within(persistence).getByLabelText("Database Type:");
    expect(Array.from(type.options).map(option => option.value)).toEqual(["redis"]);
    fireEvent.click(screen.getByRole("button", {name: "Test connections"}));
    await screen.findByText("Connections verified.");
    expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("SettingsControl", {action: "test", settings: expect.objectContaining({
        persistence_mode: "durable",
        clean_start: false,
        redis_uri: "redis://cache:*****@theater:6379/0"
    })});
});
