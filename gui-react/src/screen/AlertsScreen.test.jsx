import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import AlertsScreen from "./AlertsScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow, informationWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(), errorWindow: jest.fn(), informationWindow: jest.fn()
}));

const currentSettings = {
    enabled: true,
    rules: [
        {name: "cpu-high", metric: "cpu_percent_total", condition: "above", threshold: 80, duration_seconds: 5},
        {name: "memory-low", metric: "memory_available", condition: "below", threshold: 1024, duration_seconds: 60}
    ]
};

const currentStates = {
    result: {success: true},
    alerts: [
        {rule: "cpu-high", firing: true, since: 1700000000, value: 85.5,
         metric: "cpu_percent_total", condition: "above", threshold: 80},
        {rule: "memory-low", firing: false, value: 2048,
         metric: "memory_available", condition: "below", threshold: 1024}
    ]
};

function mockApi(onAlertControl, onGetAlerts = () => currentStates) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method === "AlertControl") {
            return Promise.resolve(onAlertControl(request));
        }
        if (method === "GetAlerts") {
            return Promise.resolve(onGetAlerts(request));
        }
        return Promise.resolve({result: {success: true}});
    });
}

const defaultAlertControl = request => request.action === "set"
    ? {result: {success: true}, settings: currentSettings, active: true}
    : {result: {success: true}, settings: currentSettings, active: true};

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

async function renderScreen(onAlertControl = defaultAlertControl, onGetAlerts = () => currentStates) {
    const api = mockApi(onAlertControl, onGetAlerts);
    render(<AlertsScreen/>);
    await waitFor(() => expect(screen.getByText("Alerts")).toBeInTheDocument());
    return api;
}

test("the page loads the rules, their settings and which are firing", async () => {
    const api = await renderScreen();

    await waitFor(() => expect(screen.getByText("Watching 2 alert rules.")).toBeInTheDocument());
    expect(screen.getByLabelText("Rule 1 name")).toHaveValue("cpu-high");
    expect(screen.getByLabelText("Rule 1 metric")).toHaveValue("cpu_percent_total");
    expect(screen.getByLabelText("Rule 1 condition")).toHaveValue("above");
    expect(screen.getByLabelText("Rule 1 threshold")).toHaveValue(80);
    expect(screen.getByLabelText("Rule 1 duration seconds")).toHaveValue(5);
    expect(screen.getByLabelText("Rule 2 name")).toHaveValue("memory-low");
    expect(screen.getByLabelText("Rule 2 metric")).toHaveValue("memory_available");
    expect(screen.getByLabelText("Rule 2 condition")).toHaveValue("below");
    expect(screen.getByLabelText("Rule 2 threshold")).toHaveValue(1024);
    expect(screen.getByLabelText("Rule 2 duration seconds")).toHaveValue(60);
    expect(screen.getByRole("checkbox", {name: /^Enabled:$/})).toBeChecked();

    expect(screen.getByText("firing")).toBeInTheDocument();
    expect(screen.getByText("ok")).toBeInTheDocument();
    expect(api).toHaveBeenCalledWith("AlertControl", {action: "get"});
    expect(api).toHaveBeenCalledWith("GetAlerts", {});
});

test("adding, editing and removing rules sends what the form holds and reports the result", async () => {
    const api = await renderScreen(
        request => request.action === "set"
            ? {
                result: {success: true},
                settings: {
                    enabled: true,
                    rules: [{name: "clients-high", metric: "clients_connected", condition: "above",
                             threshold: 25, duration_seconds: 30}]
                },
                active: true
            }
            : {result: {success: true}, settings: {enabled: false, rules: []}, active: false},
        () => ({result: {success: true}, alerts: []}));

    await waitFor(() => expect(screen.getByText("Not watching alerts.")).toBeInTheDocument());

    fireEvent.click(screen.getByRole("checkbox", {name: /^Enabled:$/}));
    fireEvent.click(screen.getByRole("button", {name: "Add rule"}));
    // A new rule starts at the minimum duration, the 5-second check interval.
    expect(screen.getByLabelText("Rule 1 duration seconds")).toHaveValue(5);
    fireEvent.change(screen.getByLabelText("Rule 1 name"), {target: {value: "clients-high"}});
    fireEvent.change(screen.getByLabelText("Rule 1 metric"), {target: {value: "clients_connected"}});
    fireEvent.change(screen.getByLabelText("Rule 1 threshold"), {target: {value: "25"}});
    fireEvent.change(screen.getByLabelText("Rule 1 duration seconds"), {target: {value: "30"}});

    // A second rule added and removed leaves only the first one.
    fireEvent.click(screen.getByRole("button", {name: "Add rule"}));
    expect(screen.getByLabelText("Rule 2 name")).toBeInTheDocument();
    fireEvent.click(screen.getByRole("button", {name: "Remove rule 2"}));
    expect(screen.queryByLabelText("Rule 2 name")).not.toBeInTheDocument();

    fireEvent.click(screen.getByRole("button", {name: "Save"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("AlertControl", {
        action: "set",
        settings: {
            enabled: true,
            rules: [{name: "clients-high", metric: "clients_connected", condition: "above",
                     threshold: 25, duration_seconds: 30}]
        }
    }));
    await waitFor(() => expect(informationWindow).toHaveBeenCalledWith(
        "Watching 1 alert rule.", "Alert rules"));
    await waitFor(() => expect(screen.getByText("Watching 1 alert rule.")).toBeInTheDocument());
    expect(screen.getByLabelText("Rule 1 name")).toHaveValue("clients-high");
});

test("a refusal is reported and nothing is claimed saved", async () => {
    await renderScreen(request => request.action === "set"
        ? {result: {success: false,
                    description: "The configuration key 'alerts.rules.name' repeats the rule 'cpu-high'."}}
        : {result: {success: true}, settings: currentSettings, active: true});

    fireEvent.click(screen.getByRole("button", {name: "Save"}));
    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't change the alert rules: The configuration key 'alerts.rules.name' repeats the rule 'cpu-high'."));
    expect(informationWindow).not.toHaveBeenCalled();
});

test("a duration below the 5-second check interval is refused before the server is asked", async () => {
    const api = await renderScreen();
    await waitFor(() => expect(screen.getByLabelText("Rule 1 duration seconds")).toHaveValue(5));

    fireEvent.change(screen.getByLabelText("Rule 1 duration seconds"), {target: {value: "4"}});
    fireEvent.click(screen.getByRole("button", {name: "Save"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Each alert rule needs a duration of at least 5 seconds.", "Alert rules"));
    const setCalls = api.mock.calls.filter(([method, request]) =>
        method === "AlertControl" && request.action === "set");
    expect(setCalls).toHaveLength(0);
    expect(informationWindow).not.toHaveBeenCalled();
});

test("a threshold that is not a number is refused before the server is asked", async () => {
    const api = await renderScreen();
    await waitFor(() => expect(screen.getByLabelText("Rule 1 threshold")).toHaveValue(80));

    fireEvent.change(screen.getByLabelText("Rule 1 threshold"), {target: {value: ""}});
    fireEvent.click(screen.getByRole("button", {name: "Save"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Each alert rule needs a numeric threshold.", "Alert rules"));
    const setCalls = api.mock.calls.filter(([method, request]) =>
        method === "AlertControl" && request.action === "set");
    expect(setCalls).toHaveLength(0);
    expect(informationWindow).not.toHaveBeenCalled();
});

test("enabled with no rules saves and says nothing is watched", async () => {
    await renderScreen(
        request => request.action === "set"
            ? {result: {success: true}, settings: {enabled: true, rules: []}, active: false}
            : {result: {success: true}, settings: {enabled: false, rules: []}, active: false},
        () => ({result: {success: true}, alerts: []}));

    await waitFor(() => expect(screen.getByText("Not watching alerts.")).toBeInTheDocument());
    fireEvent.click(screen.getByRole("checkbox", {name: /^Enabled:$/}));
    fireEvent.click(screen.getByRole("button", {name: "Save"}));

    await waitFor(() => expect(informationWindow).toHaveBeenCalledWith(
        "Alert rules are enabled, but no rules are configured: nothing is watched.", "Alert rules"));
    await waitFor(() => expect(screen.getByText(
        "Alert rules are enabled, but no rules are configured: nothing is watched.")).toBeInTheDocument());
});

test("a read failure is reported and leaves the page at its defaults", async () => {
    await renderScreen(() => ({result: {success: false, description: "The settings are not readable."}}),
        () => ({result: {success: true}, alerts: []}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't read the alert rules: The settings are not readable."));
    expect(screen.getByText("No rules configured.")).toBeInTheDocument();
    expect(screen.getByRole("checkbox", {name: /^Enabled:$/})).not.toBeChecked();
});
