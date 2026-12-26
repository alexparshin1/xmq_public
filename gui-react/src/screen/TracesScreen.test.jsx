import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import TracesScreen from "./TracesScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow, informationWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(), errorWindow: jest.fn(), informationWindow: jest.fn()
}));

const PACKET_TYPES = [
    "CONNECT", "CONNACK", "PUBLISH", "PUBACK", "PUBREC", "PUBREL", "PUBCOMP",
    "SUBSCRIBE", "SUBACK", "UNSUBSCRIBE", "UNSUBACK", "PINGREQ", "PINGRESP", "DISCONNECT"
];

const recording = (extra) => Object.assign({
    id: "trace-100-1",
    active: true,
    end_reason: "",
    client_id: "pub1",
    topic_filter: "sensors/#",
    packet_types: "PUBLISH,SUBSCRIBE",
    started_at: 1700000000,
    ended_at: 0,
    max_seconds: 300,
    max_bytes: 10485760,
    bytes_written: 128,
    packets_written: 2,
    dropped_packets: 0,
    file_name: "trace-100-1.trace"
}, extra || {});

function mockApi(handler) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method === "TraceControl") {
            return Promise.resolve(handler(request));
        }
        return Promise.resolve({result: {success: true}});
    });
}

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

async function renderScreen(handler = () => ({result: {success: true}, recordings: []})) {
    const api = mockApi(handler);
    render(<TracesScreen/>);
    await waitFor(() => expect(screen.getByText("Trace recordings")).toBeInTheDocument());
    return api;
}

test("lists recordings and shows their filters, state and counters", async () => {
    const active = recording();
    const stopped = recording({
        id: "trace-200-1", active: false, end_reason: "duration",
        client_id: "", topic_filter: "", packet_types: "PUBLISH",
        bytes_written: 2048, packets_written: 17, dropped_packets: 2,
        file_name: "trace-200-1.trace"
    });
    await renderScreen(request => request.action === "list"
        ? {result: {success: true}, recordings: [active, stopped]}
        : {result: {success: true}});

    await waitFor(() => expect(screen.getByText("trace-100-1")).toBeInTheDocument());
    expect(screen.getByText("trace-200-1")).toBeInTheDocument();
    expect(screen.getByText("recording")).toBeInTheDocument();
    expect(screen.getByText("stopped (duration limit)")).toBeInTheDocument();
    expect(screen.getByText("sensors/#")).toBeInTheDocument();
    expect(screen.getByText("PUBLISH,SUBSCRIBE")).toBeInTheDocument();
    expect(screen.getByText("128 B")).toBeInTheDocument();
    expect(screen.getByText("2.0 KB")).toBeInTheDocument();
    expect(screen.getByText("(2 dropped)")).toBeInTheDocument();
    expect(screen.getByRole("button", {name: "Stop recording trace-100-1"})).toBeInTheDocument();
    expect(screen.queryByRole("button", {name: "Stop recording trace-200-1"})).not.toBeInTheDocument();
});

test("starts a recording with the form's filters and limits", async () => {
    let items = [];
    const api = await renderScreen(request => {
        if (request.action === "list") {
            return {result: {success: true}, recordings: items};
        }
        if (request.action === "create") {
            items = [recording({
                id: "trace-300-1", client_id: request.settings.client_id,
                topic_filter: request.settings.topic_filter,
                packet_types: request.settings.packet_types
            })];
            return {result: {success: true}, recording: items[0]};
        }
        return {result: {success: true}};
    });

    await waitFor(() => expect(screen.getByText("No trace recordings.")).toBeInTheDocument());
    fireEvent.change(document.querySelector('input[name="client_id"]'), {target: {value: "pub2"}});
    fireEvent.change(document.querySelector('input[name="topic_filter"]'), {target: {value: "sensors/#"}});
    fireEvent.click(screen.getByRole("checkbox", {name: "CONNECT"}));
    fireEvent.change(document.querySelector('input[name="max_seconds"]'), {target: {value: "60"}});
    fireEvent.change(document.querySelector('input[name="max_kib"]'), {target: {value: "64"}});
    fireEvent.click(screen.getByRole("button", {name: "Start recording"}));

    const expectedTypes = PACKET_TYPES.filter(type => type !== "CONNECT").join(",");
    await waitFor(() => expect(api).toHaveBeenCalledWith("TraceControl", {
        action: "create",
        settings: {
            client_id: "pub2",
            topic_filter: "sensors/#",
            packet_types: expectedTypes,
            max_seconds: 60,
            max_bytes: 64 * 1024
        }
    }));
    await waitFor(() => expect(informationWindow).toHaveBeenCalledWith(
        "Recording trace-300-1 started.", "Trace recordings"));
    await waitFor(() => expect(screen.getByText("trace-300-1")).toBeInTheDocument());
});

test("refuses a recording with no packet types or an out-of-range limit", async () => {
    const api = await renderScreen();

    for (const type of PACKET_TYPES) {
        fireEvent.click(screen.getByRole("checkbox", {name: type}));
    }
    fireEvent.click(screen.getByRole("button", {name: "Start recording"}));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Select at least one packet type to record.", "Trace recordings"));

    fireEvent.click(screen.getByRole("checkbox", {name: "PUBLISH"}));
    fireEvent.change(document.querySelector('input[name="max_seconds"]'), {target: {value: "4"}});
    fireEvent.click(screen.getByRole("button", {name: "Start recording"}));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Maximum duration must be a whole number of seconds between 5 and 86400.", "Trace recordings"));

    const creates = api.mock.calls.filter(([method, request]) =>
        method === "TraceControl" && request.action === "create");
    expect(creates).toHaveLength(0);
    expect(informationWindow).not.toHaveBeenCalled();
});

test("stops, downloads and deletes a recording and refreshes the list", async () => {
    let items = [recording()];
    const api = await renderScreen(request => {
        if (request.action === "list") {
            return {result: {success: true}, recordings: items};
        }
        if (request.action === "stop") {
            items = [recording({active: false, end_reason: "user"})];
            return {result: {success: true}, recording: items[0]};
        }
        if (request.action === "download") {
            return {result: {success: true}, file_name: "trace-100-1.trace", content: "line 1\n"};
        }
        if (request.action === "delete") {
            items = [];
            return {result: {success: true}};
        }
        return {result: {success: true}};
    });

    await waitFor(() => expect(screen.getByText("trace-100-1")).toBeInTheDocument());
    fireEvent.click(screen.getByRole("button", {name: "Stop recording trace-100-1"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("TraceControl",
        {action: "stop", id: "trace-100-1"}));
    await waitFor(() => expect(screen.getByText("stopped (stopped)")).toBeInTheDocument());

    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    URL.createObjectURL = jest.fn(() => "blob:trace");
    URL.revokeObjectURL = jest.fn();
    fireEvent.click(screen.getByRole("button", {name: "Download recording trace-100-1"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("TraceControl",
        {action: "download", id: "trace-100-1"}));
    await waitFor(() => expect(click).toHaveBeenCalled());
    expect(URL.createObjectURL).toHaveBeenCalled();

    fireEvent.click(screen.getByRole("button", {name: "Delete recording trace-100-1"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("TraceControl",
        {action: "delete", id: "trace-100-1"}));
    await waitFor(() => expect(screen.getByText("No trace recordings.")).toBeInTheDocument());
});

test("reports a read or create refusal", async () => {
    await renderScreen(request => request.action === "list"
        ? {result: {success: true}, recordings: []}
        : {result: {success: false, description: "The trace directory cannot be created: Permission denied"}});

    fireEvent.click(screen.getByRole("button", {name: "Start recording"}));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't start the trace recording: The trace directory cannot be created: Permission denied"));

    jest.restoreAllMocks();
    mockApi(() => ({result: {success: false, description: "Not allowed"}}));
    render(<TracesScreen/>);
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't read the trace recordings: Not allowed"));
});
