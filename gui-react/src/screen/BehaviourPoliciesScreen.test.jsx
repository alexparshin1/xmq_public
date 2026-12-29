import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import BehaviourPoliciesScreen from "./BehaviourPoliciesScreen";
import ControlAPI from "../ControlAPI";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(() => Promise.resolve(true)),
    errorWindow: jest.fn(),
    informationWindow: jest.fn()
}));

const sampleRows = [
    {id: 1, name: "retransmits", enabled: true, kind: "duplicate",
     policy_action: "log", limit_per_second: 0, triggered: 3},
    {id: 2, name: "rate", enabled: true, kind: "publish_rate",
     policy_action: "disconnect", limit_per_second: 50, triggered: 17}
];

function apiMock({onList = () => {}, onSave = () => {}} = {}) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method !== "BehaviourPolicyControl") {
            return Promise.resolve({result: {success: true}});
        }
        if (request.action === "list") {
            return Promise.resolve(onList(request) ?? {result: {success: true}, list: sampleRows});
        }
        return Promise.resolve(onSave(request) ?? {result: {success: true}, message: "Changes are accepted"});
    });
}

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

test("renders the listed policies", async () => {
    apiMock();
    render(<BehaviourPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("retransmits")).toBeInTheDocument());
    expect(screen.getByText("rate")).toBeInTheDocument();
});

test("kind change narrows action options and shows the limit", async () => {
    apiMock();
    render(<BehaviourPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("retransmits")).toBeInTheDocument());

    fireEvent.click(screen.getByRole("button", {name: "Add"}));

    const kindSelect = await screen.findByLabelText("Kind:");
    expect(screen.queryByLabelText("Limit per second:")).not.toBeInTheDocument();
    expect(screen.getByLabelText("Action:")).toBeInTheDocument();

    fireEvent.change(kindSelect, {target: {value: "publish_rate"}});

    expect(await screen.findByLabelText("Limit per second:")).toBeInTheDocument();
    const actionOptions = Array.from(screen.getByLabelText("Action:").options).map(o => o.value);
    expect(actionOptions).toEqual(["log", "silent", "disconnect"]);

    fireEvent.change(kindSelect, {target: {value: "duplicate"}});
    expect(screen.queryByLabelText("Limit per second:")).not.toBeInTheDocument();
    const duplicateOptions = Array.from(screen.getByLabelText("Action:").options).map(o => o.value);
    expect(duplicateOptions).toEqual(["allow", "log", "silent"]);
});

test("saving a policy calls BehaviourPolicyControl with the create action", async () => {
    const onSave = jest.fn(() => ({result: {success: true}, message: "Changes are accepted"}));
    const api = apiMock({onSave});
    render(<BehaviourPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("retransmits")).toBeInTheDocument());

    fireEvent.click(screen.getByRole("button", {name: "Add"}));
    fireEvent.change(await screen.findByLabelText("Name:"), {target: {value: "new-policy"}});
    fireEvent.change(screen.getByLabelText("Kind:"), {target: {value: "publish_rate"}});
    fireEvent.change(await screen.findByLabelText("Limit per second:"), {target: {value: "25"}});
    fireEvent.change(screen.getByLabelText("Action:"), {target: {value: "disconnect"}});
    fireEvent.click(screen.getByRole("button", {name: "Ok"}));

    await waitFor(() => expect(onSave).toHaveBeenCalled());
    expect(onSave).toHaveBeenCalledWith({
        action: "create",
        name: "new-policy",
        enabled: true,
        kind: "publish_rate",
        policy_action: "disconnect",
        limit_per_second: 25
    });
    expect(api).toHaveBeenCalledWith("BehaviourPolicyControl", expect.objectContaining({action: "create"}), true);
});

test("deleting a policy asks for confirmation first", async () => {
    const {confirmationWindow} = await import("../components/MessageWindow");
    confirmationWindow.mockResolvedValue(false);
    const api = apiMock({onSave: jest.fn()});
    render(<BehaviourPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("retransmits")).toBeInTheDocument());

    fireEvent.click(screen.getByText("retransmits"));
    await waitFor(() => expect(screen.getByRole("button", {name: "Remove"})).toBeInTheDocument());
    fireEvent.click(screen.getByRole("button", {name: "Remove"}));
    await waitFor(() => expect(confirmationWindow).toHaveBeenCalled());
    expect(api).not.toHaveBeenCalledWith("BehaviourPolicyControl", expect.objectContaining({action: "delete"}));
});
