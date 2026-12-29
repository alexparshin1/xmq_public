import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import SparkplugScreen from "./SparkplugScreen";
import ControlAPI from "../ControlAPI";

function apiMock({settings = {enabled: false, namespace: "spBv1.0", rewrite_ndeath_timestamp: false, validate_payloads: false, invalid_action: "log", publish_json: false, fanout_metrics: false}, onSet = () => {}} = {}) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method !== "SparkplugControl") {
            return Promise.resolve({result: {success: true}});
        }
        if (request.action === "get") {
            return Promise.resolve({result: {success: true}, settings});
        }
        return Promise.resolve(onSet(request) ?? {result: {success: true}, settings: request.settings, message: "Sparkplug settings saved"});
    });
}

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

test("loads and saves the Sparkplug settings", async () => {
    const onSet = jest.fn(request => ({result: {success: true}, settings: request.settings, message: "Sparkplug settings saved"}));
    const api = apiMock({onSet});
    render(<SparkplugScreen/>);
    await waitFor(() => expect(screen.getByLabelText("Namespace:")).toHaveValue("spBv1.0"));

    fireEvent.click(screen.getByLabelText("Enabled:"));
    fireEvent.change(screen.getByLabelText("Namespace:"), {target: {value: "spBv2.0"}});
    fireEvent.click(screen.getByLabelText("Rewrite NDEATH timestamp:"));
    fireEvent.click(screen.getByLabelText("Validate payloads:"));
    fireEvent.change(screen.getByLabelText("Invalid payload action:"), {target: {value: "reject"}});
    fireEvent.click(screen.getByLabelText("Publish JSON:"));
    fireEvent.click(screen.getByLabelText("Fan out metrics:"));
    fireEvent.click(screen.getByRole("button", {name: "Save"}));

    await waitFor(() => expect(onSet).toHaveBeenCalled());
    expect(onSet).toHaveBeenCalledWith({
        action: "set",
        settings: {
            enabled: true, namespace: "spBv2.0", rewrite_ndeath_timestamp: true,
            validate_payloads: true, invalid_action: "reject", publish_json: true, fanout_metrics: true
        }
    });
    expect(api).toHaveBeenCalledWith("SparkplugControl", expect.objectContaining({action: "set"}), true);
    await waitFor(() => expect(screen.getByText("Sparkplug settings saved")).toBeInTheDocument());
});
