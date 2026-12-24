import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import PersistenceScreen from "./PersistenceScreen";
import ControlAPI from "../ControlAPI";
import {confirmationWindow, errorWindow, informationWindow} from "../components/MessageWindow";

jest.mock("../components/HelpButton", () => () => null);
jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(),
    errorWindow: jest.fn(),
    informationWindow: jest.fn()
}));

const persistence = (overrides = {}) => ({
    result: {success: true},
    persistence: {
        uri: "redis://localhost:6379",
        redis_uri: "redis://localhost:6379",
        enabled: true,
        clean_start: false,
        max_storage_connections: 2,
        max_redis_connections: 2,
        max_queued_writes: 1000,
        ack_after_store: false,
        ...overrides
    }
});

beforeEach(() => {
    confirmationWindow.mockResolvedValue(true);
    errorWindow.mockResolvedValue(undefined);
    informationWindow.mockResolvedValue(undefined);
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, body) =>
        Promise.resolve(body.action === "get" ? persistence() : null));
});

afterEach(() => {
    jest.restoreAllMocks();
    jest.clearAllMocks();
});

async function loadedScreen(data = persistence()) {
    ControlAPI.asyncMakeAPICall.mockImplementation((method, body) =>
        Promise.resolve(body.action === "get" ? data : null));
    render(<PersistenceScreen/>);
    await waitFor(() => expect(screen.getByRole("button", {name: "Apply mode and restart MQTT"})).toBeEnabled());
}

test("persistent mode offers Redis and SQL database types", async () => {
    await loadedScreen();
    const select = screen.getByLabelText("Persistence database type");
    expect(Array.from(select.options).map(option => option.value)).toEqual(["redis", "postgresql", "mysql", "sqlite3"]);
    expect(screen.getByLabelText("Host:")).toHaveValue("localhost");
});

test("durable mode limits the database type to Redis and switches away from SQL", async () => {
    await loadedScreen();
    fireEvent.change(screen.getByLabelText("Persistence database type"), {target: {value: "postgresql"}});
    expect(screen.getByLabelText("Persistence database type")).toHaveValue("postgresql");
    fireEvent.change(screen.getByLabelText("Mode:"), {target: {value: "durable"}});
    const select = screen.getByLabelText("Persistence database type");
    expect(Array.from(select.options).map(option => option.value)).toEqual(["redis"]);
    expect(select).toHaveValue("redis");
    expect(screen.getByLabelText("Host:")).toHaveValue("localhost");
});

test("sends a PostgreSQL URI and generic storage fields in persistent mode", async () => {
    await loadedScreen();
    fireEvent.change(screen.getByLabelText("Persistence database type"), {target: {value: "postgresql"}});
    fireEvent.change(screen.getByLabelText("Database host:"), {target: {value: "theater:5433"}});
    fireEvent.change(screen.getByLabelText("Database:"), {target: {value: "xmq_state"}});
    fireEvent.change(screen.getByLabelText("Database user:"), {target: {value: "xmq@team"}});
    fireEvent.change(screen.getByLabelText("Database password:"), {target: {value: "s:e/cr@t"}});
    fireEvent.click(screen.getByRole("button", {name: "Apply mode and restart MQTT"}));
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("PersistenceControl", {
        action: "apply",
        persistence: expect.objectContaining({
            uri: "postgresql://xmq%40team:s%3Ae%2Fcr%40t@theater:5433/xmq_state",
            enabled: true,
            ack_after_store: false,
            max_storage_connections: 2
        })
    }));
});

test("shows the REST refusal and does not report success", async () => {
    await loadedScreen();
    ControlAPI.asyncMakeAPICall.mockImplementation((method, body) => {
        if (body.action === "get") {
            return Promise.resolve(persistence());
        }
        return Promise.resolve({result: {
            success: false,
            description: "The configuration key 'persistence.ack_after_store' requires Redis storage"
        }});
    });
    fireEvent.change(screen.getByLabelText("Mode:"), {target: {value: "durable"}});
    fireEvent.click(screen.getByRole("button", {name: "Apply mode and restart MQTT"}));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(expect.stringContaining(
        "persistence.ack_after_store")));
    expect(informationWindow).not.toHaveBeenCalled();
});
