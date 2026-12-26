import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import DiagnosticArchiveScreen from "./DiagnosticArchiveScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(), errorWindow: jest.fn(), informationWindow: jest.fn()
}));

const zipBase64 = Buffer.from([0x50, 0x4b, 0x03, 0x04, 0x74, 0x65, 0x73, 0x74]).toString("base64");

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

test("downloads the archive returned by GetDiagnosticArchive", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: true},
        file_name: "diagnostics-node-a-20261226.zip",
        content: zipBase64,
        size_bytes: 8
    });
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    URL.createObjectURL = jest.fn(() => "blob:archive");
    URL.revokeObjectURL = jest.fn();

    render(<DiagnosticArchiveScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Download diagnostic archive"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("GetDiagnosticArchive", {}));
    await waitFor(() => expect(click).toHaveBeenCalled());
    expect(URL.createObjectURL).toHaveBeenCalledTimes(1);
    const blob = URL.createObjectURL.mock.calls[0][0];
    expect(blob.size).toBe(8);
    expect(blob.type).toBe("application/zip");
    await waitFor(() => expect(screen.getByText(
        "Last archive downloaded: diagnostics-node-a-20261226.zip (8 bytes).")).toBeInTheDocument());
    expect(errorWindow).not.toHaveBeenCalled();
});

test("reports a refusal and does not start a download", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: false, description: "The log directory is not readable"}
    });
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    URL.createObjectURL = jest.fn();

    render(<DiagnosticArchiveScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Download diagnostic archive"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't build the diagnostic archive: The log directory is not readable"));
    expect(click).not.toHaveBeenCalled();
    expect(URL.createObjectURL).not.toHaveBeenCalled();
});
