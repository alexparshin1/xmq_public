import React from "react";
import {fireEvent, render, screen, waitFor, within} from "@testing-library/react";
import SessionsScreen from "./SessionsScreen";
import ControlAPI from "../ControlAPI";
import {ALL_PERMISSIONS} from "../utils/permissions";
import {confirmationWindow, errorWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(),
    errorWindow: jest.fn()
}));

const sessions = [
    {
        client_id: "online-persistent", online: true, persistent: true,
        queued_messages: 0, subscription_count: 1, connected_at: "2026-12-25T10:00:00Z"
    },
    {
        client_id: "offline-persistent", online: false, persistent: true,
        queued_messages: 3, subscription_count: 2
    },
    {client_id: "online-clean", online: true, persistent: false, queued_messages: 0, subscription_count: 0}
];

const initialSubscriptions = [{topic: "sensors/#", qos: 1, options: 0}];

function mockApi(onClientControl) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method === "GetClientSessions") {
            return Promise.resolve({result: {success: true}, has_more: false, client_sessions: sessions});
        }
        if (method === "ClientControl") {
            return Promise.resolve(onClientControl(request));
        }
        return Promise.resolve({result: {success: true}});
    });
}

function rowOf(clientId) {
    return screen.getByText(clientId).closest("tr");
}

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
    ControlAPI.permissions = new Set(ALL_PERMISSIONS);
    confirmationWindow.mockResolvedValue(true);
});

afterEach(() => {
    ControlAPI.permissions = new Set();
    jest.restoreAllMocks();
});

async function renderScreen(onClientControl = () => ({result: {success: true}})) {
    const api = mockApi(onClientControl);
    render(<SessionsScreen/>);
    await waitFor(() => expect(screen.getByText("online-persistent")).toBeInTheDocument());
    return api;
}

test("each session offers the actions that apply to it", async () => {
    await renderScreen();

    const onlinePersistent = rowOf("online-persistent");
    expect(within(onlinePersistent).getByRole("button", {name: "Disconnect"})).toBeInTheDocument();
    expect(within(onlinePersistent).getByRole("button", {name: "Disconnect with will"})).toBeInTheDocument();
    expect(within(onlinePersistent).getByRole("button", {name: "Delete"})).toBeInTheDocument();
    expect(within(onlinePersistent).getByRole("button", {name: "Subscriptions"})).toBeInTheDocument();

    const offlinePersistent = rowOf("offline-persistent");
    expect(within(offlinePersistent).queryByRole("button", {name: "Disconnect"})).not.toBeInTheDocument();
    expect(within(offlinePersistent).getByRole("button", {name: "Delete"})).toBeInTheDocument();

    const onlineClean = rowOf("online-clean");
    expect(within(onlineClean).queryByRole("button", {name: "Delete"})).not.toBeInTheDocument();
    expect(within(onlineClean).getByRole("button", {name: "Disconnect"})).toBeInTheDocument();
});

test("disconnect asks for confirmation and sends the will choice", async () => {
    const api = await renderScreen();

    confirmationWindow.mockResolvedValueOnce(false);
    fireEvent.click(within(rowOf("online-persistent")).getByRole("button", {name: "Disconnect"}));
    await waitFor(() => expect(confirmationWindow).toHaveBeenCalledTimes(1));
    expect(api).not.toHaveBeenCalledWith("ClientControl", expect.anything(), expect.anything());

    confirmationWindow.mockResolvedValueOnce(true);
    fireEvent.click(within(rowOf("online-persistent")).getByRole("button", {name: "Disconnect"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("ClientControl",
        {action: "disconnect", client_id: "online-persistent", publish_will: false}, true));
    expect(errorWindow).not.toHaveBeenCalled();

    confirmationWindow.mockResolvedValueOnce(true);
    fireEvent.click(within(rowOf("online-persistent")).getByRole("button", {name: "Disconnect with will"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("ClientControl",
        {action: "disconnect", client_id: "online-persistent", publish_will: true}, true));
});

test("deleting a session is confirmed and reports a refusal", async () => {
    const api = await renderScreen(request => request.action === "delete_session"
        ? {result: {success: false, description: "Session 'offline-persistent' does not exist."}}
        : {result: {success: true}});

    fireEvent.click(within(rowOf("offline-persistent")).getByRole("button", {name: "Delete"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("ClientControl",
        {action: "delete_session", client_id: "offline-persistent"}, true));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        expect.stringContaining("does not exist")));
    expect(confirmationWindow).toHaveBeenCalledWith(expect.stringContaining("offline-persistent"), "Delete session");
});

test("the subscriptions dialog lists, adds and removes subscriptions", async () => {
    let current = initialSubscriptions;
    const api = await renderScreen(request => {
        if (request.action === "list_subscriptions") {
            return {result: {success: true}, subscription: current};
        }
        if (request.action === "subscribe") {
            current = [...current, {topic: request.topic, qos: request.qos, options: 0}];
            return {result: {success: true}, subscription: current};
        }
        if (request.action === "unsubscribe") {
            current = current.filter(subscription => subscription.topic !== request.topic);
            return {result: {success: true}, subscription: current};
        }
        return {result: {success: true}};
    });

    fireEvent.click(within(rowOf("online-persistent")).getByRole("button", {name: "Subscriptions"}));
    const dialog = await screen.findByRole("dialog", {name: "Subscriptions"});
    await waitFor(() => expect(within(dialog).getByText("sensors/#")).toBeInTheDocument());
    expect(api).toHaveBeenCalledWith("ClientControl",
        {action: "list_subscriptions", client_id: "online-persistent"}, true);

    fireEvent.change(within(dialog).getByLabelText("Topic filter"), {target: {value: "devices/+/state"}});
    fireEvent.change(within(dialog).getByLabelText("QoS"), {target: {value: "2"}});
    fireEvent.click(within(dialog).getByRole("button", {name: "Add"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("ClientControl",
        {action: "subscribe", client_id: "online-persistent", topic: "devices/+/state", qos: 2}, true));
    await waitFor(() => expect(within(dialog).getByText("devices/+/state")).toBeInTheDocument());

    confirmationWindow.mockResolvedValueOnce(true);
    fireEvent.click(within(dialog).getAllByRole("button", {name: "Remove"})[0]);
    await waitFor(() => expect(api).toHaveBeenCalledWith("ClientControl",
        {action: "unsubscribe", client_id: "online-persistent", topic: "sensors/#"}, true));
    await waitFor(() => expect(within(dialog).queryByText("sensors/#")).not.toBeInTheDocument());

    fireEvent.click(within(dialog).getByRole("button", {name: "Close"}));
    expect(screen.queryByRole("dialog", {name: "Subscriptions"})).not.toBeInTheDocument();
});

test("a failed subscription list is shown in the dialog", async () => {
    await renderScreen(request => {
        if (request.action === "list_subscriptions") {
            return {result: {success: false, description: "Session 'online-persistent' does not exist."}};
        }
        return {result: {success: true}};
    });

    fireEvent.click(within(rowOf("online-persistent")).getByRole("button", {name: "Subscriptions"}));
    const dialog = await screen.findByRole("dialog", {name: "Subscriptions"});
    await waitFor(() => expect(within(dialog).getByRole("alert")).toHaveTextContent("does not exist"));
});

test("a read-only account sees sessions but no action controls", async () => {
    ControlAPI.permissions = new Set(["read_state"]);
    await renderScreen();

    expect(screen.queryByRole("columnheader", {name: "Actions"})).not.toBeInTheDocument();
    expect(screen.queryByRole("button", {name: "Disconnect"})).not.toBeInTheDocument();
    expect(screen.queryByRole("button", {name: "Delete"})).not.toBeInTheDocument();
    expect(screen.queryByRole("button", {name: "Subscriptions"})).not.toBeInTheDocument();
});
