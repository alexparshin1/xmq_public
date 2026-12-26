import React from "react";
import {fireEvent, render, screen, waitFor} from "@testing-library/react";
import BackupScreen from "./BackupScreen";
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
    delete window.showSaveFilePicker;
});

test("downloads the backup archive returned by GetBackupArchive", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: true},
        file_name: "xmq-backup-node-a-20261227.zip",
        content: zipBase64,
        size_bytes: 8
    });
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    URL.createObjectURL = jest.fn(() => "blob:backup");
    URL.revokeObjectURL = jest.fn();

    render(<BackupScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Make backup"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("GetBackupArchive", {}));
    await waitFor(() => expect(click).toHaveBeenCalled());
    const blob = URL.createObjectURL.mock.calls[0][0];
    expect(blob.size).toBe(8);
    expect(blob.type).toBe("application/zip");
    await waitFor(() => expect(screen.getByText(
        "Last archive saved: xmq-backup-node-a-20261227.zip (8 bytes).")).toBeInTheDocument());
    expect(errorWindow).not.toHaveBeenCalled();
});

test("asks for the destination directory and file name through the Save As dialog", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: true},
        file_name: "xmq-backup-node-a-20261227.zip",
        content: zipBase64,
        size_bytes: 8
    });
    const write = jest.fn(() => Promise.resolve());
    const close = jest.fn(() => Promise.resolve());
    window.showSaveFilePicker = jest.fn(() => Promise.resolve({
        name: "my-backup.zip",
        createWritable: () => Promise.resolve({write, close})
    }));
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});

    render(<BackupScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Make backup"}));

    await waitFor(() => expect(window.showSaveFilePicker).toHaveBeenCalledWith(expect.objectContaining({
        suggestedName: "xmq-backup-node-a-20261227.zip"
    })));
    await waitFor(() => expect(close).toHaveBeenCalled());
    expect(write).toHaveBeenCalledWith(expect.any(Blob));
    expect(write.mock.calls[0][0].size).toBe(8);
    expect(click).not.toHaveBeenCalled();
    expect(errorWindow).not.toHaveBeenCalled();
    await waitFor(() => expect(screen.getByText(
        "Last archive saved: my-backup.zip (8 bytes).")).toBeInTheDocument());
});

test("does not report an error when the Save As dialog is cancelled", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: true},
        file_name: "xmq-template-node-a-20261227.zip",
        content: zipBase64,
        size_bytes: 8
    });
    window.showSaveFilePicker = jest.fn(() => Promise.reject(Object.assign(new Error("cancelled"), {name: "AbortError"})));
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});

    render(<BackupScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Make template"}));

    await waitFor(() => expect(window.showSaveFilePicker).toHaveBeenCalled());
    expect(errorWindow).not.toHaveBeenCalled();
    expect(click).not.toHaveBeenCalled();
});

test("downloads the deployment template returned by GetTemplateArchive", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: true},
        file_name: "xmq-template-node-a-20261227.zip",
        content: zipBase64,
        size_bytes: 8
    });
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    URL.createObjectURL = jest.fn(() => "blob:template");
    URL.revokeObjectURL = jest.fn();

    render(<BackupScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Make template"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("GetTemplateArchive", {}));
    await waitFor(() => expect(click).toHaveBeenCalled());
    expect(errorWindow).not.toHaveBeenCalled();
});

test("reports a refusal and does not start a download", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockResolvedValue({
        result: {success: false, description: "The configuration database is not available"}
    });
    const click = jest.spyOn(HTMLAnchorElement.prototype, "click").mockImplementation(() => {});
    URL.createObjectURL = jest.fn();

    render(<BackupScreen/>);
    fireEvent.click(screen.getByRole("button", {name: "Make backup"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't build the backup: The configuration database is not available"));
    expect(click).not.toHaveBeenCalled();
    expect(URL.createObjectURL).not.toHaveBeenCalled();
});
