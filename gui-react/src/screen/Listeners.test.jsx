import React from "react";
import {render, screen, fireEvent, waitFor} from "@testing-library/react";
import {MemoryRouter} from "react-router-dom";
import ListenersScreen from "./Listeners";
import ControlAPI from "../ControlAPI";
import {errorWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    errorWindow: jest.fn(),
    informationWindow: jest.fn(),
    confirmationWindow: jest.fn()
}));

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((service, request) =>
        Promise.resolve({result: {success: true}, list: request && request.action === "list"
            ? [
                {id: 1, name: "mqtt", port: 1883, protocol: "MQTT", enable: true},
                {id: 2, name: "local", path: "/run/xmq/mqtt.sock", protocol: "MQTT", enable: true}
            ]
            : undefined}));
});

afterEach(() => {
    jest.restoreAllMocks();
});

/** The open dialog's title bar, or null when no dialog is open. */
function dialogTitle() {
    return document.querySelector(".modalBackground .modalContainer .title");
}

/** The dialog's input for a field, by its name. */
function fieldInput(fieldName) {
    return document.querySelector(
        `.modalBackground input[name="${fieldName}"], .modalBackground select[name="${fieldName}"]`);
}

test("the table shows the saved addresses, not the socket domain", async () => {
    render(<MemoryRouter><ListenersScreen/></MemoryRouter>);
    await waitFor(() => expect(screen.queryAllByRole("columnheader")).not.toHaveLength(0));

    expect(screen.getByRole("columnheader", {name: "Port"})).toBeInTheDocument();
    expect(screen.getByRole("columnheader", {name: "Socket path"})).toBeInTheDocument();
    expect(screen.queryByRole("columnheader", {name: "Socket domain"})).not.toBeInTheDocument();
});

test("the Add editor opens on TCP and swaps the address field with the domain", async () => {
    render(<MemoryRouter><ListenersScreen/></MemoryRouter>);
    await waitFor(() => expect(screen.queryAllByRole("columnheader")).not.toHaveLength(0));

    fireEvent.click(screen.getByRole("button", {name: "Add"}));
    await waitFor(() => expect(dialogTitle()?.textContent).toBe("Add New Listener"));

    // The dialog asks for the domain and shows the port; the socket path is not there.
    expect(document.querySelector(".modalBackground").textContent).toContain("Socket domain");
    expect(fieldInput("port")).toBeInTheDocument();
    expect(fieldInput("path")).not.toBeInTheDocument();

    // Local socket swaps the two.
    fireEvent.change(fieldInput("socket_domain"), {target: {value: "Local socket"}});
    expect(fieldInput("port")).not.toBeInTheDocument();
    expect(fieldInput("path")).toBeInTheDocument();
});

test("Ok on a TCP listener with no port refuses in place", async () => {
    render(<MemoryRouter><ListenersScreen/></MemoryRouter>);
    await waitFor(() => expect(screen.queryAllByRole("columnheader")).not.toHaveLength(0));

    fireEvent.click(screen.getByRole("button", {name: "Add"}));
    await waitFor(() => expect(dialogTitle()?.textContent).toBe("Add New Listener"));

    fireEvent.click(document.querySelectorAll(".modalBackground .modalFooter button")[0]);
    // The dialog stays open with the refusal beside the footer: the typed value is not lost.
    await waitFor(() => expect(document.querySelector(".modalBackground .dialogError")
        ?.textContent).toContain("needs a port"));
    expect(dialogTitle()?.textContent).toBe("Add New Listener");
    // Nothing was sent to the server.
    expect(ControlAPI.asyncMakeAPICall.mock.calls.some(([, request]) => request.action === "add"))
        .toBe(false);
});

test("a TCP listener is saved with its port and no path", async () => {
    const instance = new ListenersScreen({});
    instance.onRowDataChange("add", {
        name: "mqtt2", port: 1884, socket_domain: "TCP", protocol: "MQTT", enable: true
    });
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalled());
    const call = ControlAPI.asyncMakeAPICall.mock.calls.find(
        ([service, request]) => service === "ListenerControl" && request.action === "add");
    expect(call[1].listener.port).toBe(1884);
    expect(call[1].listener.path).toBeUndefined();
    expect(call[1].listener.socket_domain).toBeUndefined();
    expect(errorWindow).not.toHaveBeenCalled();
});

test("a local-socket listener is saved with its path and no port", async () => {
    const instance = new ListenersScreen({});
    instance.onRowDataChange("add", {
        name: "local2", path: "/run/xmq/local.sock", socket_domain: "Local socket",
        protocol: "MQTT", enable: true
    });
    await waitFor(() => expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalled());
    const call = ControlAPI.asyncMakeAPICall.mock.calls.find(
        ([service, request]) => service === "ListenerControl" && request.action === "add");
    expect(call[1].listener.path).toBe("/run/xmq/local.sock");
    expect(call[1].listener.port).toBeUndefined();
    expect(call[1].listener.socket_domain).toBeUndefined();
    expect(errorWindow).not.toHaveBeenCalled();
});

test("the Ok check refuses a port outside 1..65535", () => {
    const instance = new ListenersScreen({});
    expect(instance.validateListener({socket_domain: "TCP", port: ""}))
        .toContain("needs a port");
    expect(instance.validateListener({socket_domain: "TCP", port: 0})).toContain("1 to 65535");
    expect(instance.validateListener({socket_domain: "TCP", port: 65536})).toContain("1 to 65535");
    expect(instance.validateListener({socket_domain: "TCP", port: 18.5})).toContain("1 to 65535");
    expect(instance.validateListener({socket_domain: "TCP", port: 1883})).toBeNull();
});

test("the Ok check refuses an empty or relative socket path", () => {
    const instance = new ListenersScreen({});
    expect(instance.validateListener({socket_domain: "Local socket", path: ""}))
        .toContain("needs a socket path");
    expect(instance.validateListener({socket_domain: "Local socket", path: "run/xmq/mqtt.sock"}))
        .toContain("must be absolute");
    expect(instance.validateListener({socket_domain: "Local socket", path: "/run/xmq/mqtt.sock"}))
        .toBeNull();
});

test("removing a listener sends its row and checks no address", () => {
    const instance = new ListenersScreen({});
    instance.onRowDataChange("remove", {id: 7, name: "gone", socket_domain: "TCP", enable: true});
    expect(errorWindow).not.toHaveBeenCalled();
    expect(ControlAPI.asyncMakeAPICall).toHaveBeenCalledWith("ListenerControl", {
        action: "remove",
        listener: expect.objectContaining({id: 7})
    });
});
