import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import OtlpScreen from "./OtlpScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow, informationWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(), errorWindow: jest.fn(), informationWindow: jest.fn()
}));

const currentSettings = {
    enabled: false,
    endpoint: "",
    interval_seconds: 60,
    username: "",
    password: "",
    logs_enabled: false,
    log_min_priority: "info",
    ca_file: ""
};

function mockApi(onOtlpControl) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method === "OtlpControl") {
            return Promise.resolve(onOtlpControl(request));
        }
        return Promise.resolve({result: {success: true}});
    });
}

beforeEach(() => {
    jest.clearAllMocks();
    // connected() reads the token, and a page that is not signed in never calls the API at all.
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

async function renderScreen(onOtlpControl = () => ({result: {success: true}, settings: currentSettings, active: false})) {
    const api = mockApi(onOtlpControl);
    render(<OtlpScreen/>);
    await waitFor(() => expect(screen.getByText("OpenTelemetry")).toBeInTheDocument());
    return api;
}

function field(name) {
    return screen.getByRole("textbox", {name: new RegExp("^" + name + ":$")});
}

function numberField(name) {
    // The numeric input carries no id of its own, so the label's for-attribute cannot find it;
    // the input is located by the name of the field it edits instead.
    const input = document.querySelector(`input[name="${name}"]`);
    expect(input).not.toBeNull();
    return input;
}

function checkbox(name) {
    return screen.getByRole("checkbox", {name: new RegExp("^" + name + ":$")});
}

test("the page loads the server's OTLP settings and reports whether export runs", async () => {
    await renderScreen(() => ({result: {success: true}, settings: {
        enabled: true,
        endpoint: "http://collector.example:43181",
        interval_seconds: 30,
        username: "collector",
        password: "*****",
        logs_enabled: true,
        log_min_priority: "warning",
        ca_file: "/etc/xmq/collector.pem"
    }, active: true}));

    await waitFor(() => expect(screen.getByText("Exporting to http://collector.example:43181.")).toBeInTheDocument());
    expect(field("Endpoint")).toHaveValue("http://collector.example:43181");
    expect(numberField("interval_seconds")).toHaveValue(30);
    expect(field("Username")).toHaveValue("collector");
    expect(field("CA file")).toHaveValue("/etc/xmq/collector.pem");
    expect(checkbox("Enabled")).toBeChecked();
    expect(checkbox("Send log lines")).toBeChecked();
    expect(screen.getByLabelText("Minimum priority:")).toHaveValue("warning");
});

test("the mask stays unchanged when the username is not, and a refusal is reported", async () => {
    const api = await renderScreen(request => {
        if (request.action === "set" && request.settings.username === "") {
            return {result: {success: false, description: "An OTLP password requires a username."}};
        }
        return {result: {success: true}, settings: currentSettings, active: false};
    });

    // The page never receives the password - the field shows the mask, and an unchanged mask is
    // sent back as it is, so a save does not clear the password that is in place.
    fireEvent.change(field("Username"), {target: {value: ""}});
    fireEvent.click(screen.getByRole("button", {name: "Save"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("OtlpControl", {
        action: "set",
        settings: expect.objectContaining({username: "", password: ""})
    }));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't change the OpenTelemetry settings: An OTLP password requires a username."));

    expect(informationWindow).not.toHaveBeenCalled();
});

test("a successful save replaces the fields and says what the exporter now does", async () => {
    await renderScreen(request => request.action === "set" ? {
        result: {success: true},
        settings: {
            enabled: true,
            endpoint: "http://127.0.0.1:4318",
            interval_seconds: 10,
            username: "collector",
            password: "*****",
            logs_enabled: false,
            log_min_priority: "info",
            ca_file: ""
        },
        active: true
    } : {result: {success: true}, settings: currentSettings, active: false});

    fireEvent.change(field("Endpoint"), {target: {value: "http://127.0.0.1:4318"}});
    fireEvent.change(numberField("interval_seconds"), {target: {value: "10"}});
    fireEvent.click(screen.getByRole("button", {name: "Save"}));

    await waitFor(() => expect(informationWindow).toHaveBeenCalledWith(
        "OpenTelemetry is now exporting to http://127.0.0.1:4318.", "OpenTelemetry settings"));
    await waitFor(() => expect(screen.getByText("Exporting to http://127.0.0.1:4318.")).toBeInTheDocument());
});

test("a read failure is reported and leaves the page at its defaults", async () => {
    await renderScreen(() => ({result: {success: false, description: "The settings are not readable."}}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't read the OpenTelemetry settings: The settings are not readable."));
    expect(numberField("interval_seconds")).toHaveValue(60);
    expect(checkbox("Enabled")).not.toBeChecked();
});