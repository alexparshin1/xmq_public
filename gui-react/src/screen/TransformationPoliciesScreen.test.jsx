import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import TransformationPoliciesScreen from "./TransformationPoliciesScreen";
import ControlAPI from "../ControlAPI";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(() => Promise.resolve(true)),
    errorWindow: jest.fn(),
    informationWindow: jest.fn()
}));

const sampleRows = [
    {id: 1, name: "tag", enabled: true, topic_filter: "sensors/+",
     script: "return payload + '!';", evaluated: 3, transformed: 2, failed: 0}
];

function apiMock({onList = () => {}, onSave = () => {}} = {}) {
    return jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((method, request) => {
        if (method !== "TransformationPolicyControl") {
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

test("renders the listed transformation policies", async () => {
    apiMock();
    render(<TransformationPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("tag")).toBeInTheDocument());
    expect(screen.getByText("sensors/+")).toBeInTheDocument();
});

test("saving a policy sends script to TransformationPolicyControl", async () => {
    const onSave = jest.fn(() => ({result: {success: true}, message: "Changes are accepted"}));
    const api = apiMock({onSave});
    render(<TransformationPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("tag")).toBeInTheDocument());

    fireEvent.click(screen.getByRole("button", {name: "Add"}));
    await waitFor(() => expect(document.querySelector('input[name="name"]')).not.toBeNull());
    fireEvent.change(document.querySelector('input[name="name"]'), {target: {value: "rewrite"}});
    fireEvent.change(document.querySelector('input[name="topic_filter"]'), {target: {value: "devices/#"}});
    fireEvent.change(document.querySelector('textarea[name="script"]'), {target: {value: "return payload;"}});
    fireEvent.click(screen.getByRole("button", {name: "Ok"}));

    await waitFor(() => expect(onSave).toHaveBeenCalled());
    expect(onSave).toHaveBeenCalledWith({
        action: "create",
        name: "rewrite",
        enabled: true,
        topic_filter: "devices/#",
        script: "return payload;"
    });
    expect(api).toHaveBeenCalledWith("TransformationPolicyControl", expect.objectContaining({action: "create"}), true);
});

test("deleting a policy asks for confirmation", async () => {
    const {confirmationWindow} = await import("../components/MessageWindow");
    confirmationWindow.mockResolvedValue(false);
    const api = apiMock({onSave: jest.fn()});
    render(<TransformationPoliciesScreen/>);
    await waitFor(() => expect(screen.getByText("tag")).toBeInTheDocument());

    fireEvent.click(screen.getByText("tag"));
    await waitFor(() => expect(screen.getByRole("button", {name: "Remove"})).toBeInTheDocument());
    fireEvent.click(screen.getByRole("button", {name: "Remove"}));
    await waitFor(() => expect(confirmationWindow).toHaveBeenCalled());
    expect(api).not.toHaveBeenCalledWith("TransformationPolicyControl", expect.objectContaining({action: "delete"}));
});
