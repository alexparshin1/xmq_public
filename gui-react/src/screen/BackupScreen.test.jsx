import React from "react";
import {fireEvent, render, screen, waitFor, within} from "@testing-library/react";
import BackupScreen from "./BackupScreen";
import ControlAPI from "../ControlAPI";
import {confirmationWindow, errorWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    confirmationWindow: jest.fn(), errorWindow: jest.fn(), informationWindow: jest.fn()
}));

function defaultReply()
{
    return {
        result: {success: true},
        directory: "/srv/backups/xmq",
        backup_name: "xmq-backup-node-a-20261227.zip",
        template_name: "xmq-template-node-a-20261227.zip"
    };
}

async function openDialog(buttonName, dialogName)
{
    await waitFor(() => expect(screen.getByRole("button", {name: buttonName})).not.toBeDisabled());
    fireEvent.click(screen.getByRole("button", {name: buttonName}));
    return screen.getByRole("dialog", {name: dialogName});
}

beforeEach(() => {
    jest.clearAllMocks();
    ControlAPI.token = "a session";
});

afterEach(() => {
    jest.restoreAllMocks();
});

test("asks for directory and backup name and saves the archive on the host", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((operation, payload) => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        if (operation === "GetBackupArchive") {
            return Promise.resolve({
                result: {success: true},
                file_name: payload.name,
                file_path: payload.directory + "/" + payload.name,
                size_bytes: 8,
                content: ""
            });
        }
        return Promise.reject(new Error("unexpected " + operation));
    });

    render(<BackupScreen/>);
    const dialog = await openDialog("Make backup", "Make backup");
    expect(within(dialog).getByLabelText("Directory:")).toHaveValue("/srv/backups/xmq");
    expect(within(dialog).getByLabelText("Backup name:")).toHaveValue("xmq-backup-node-a-20261227.zip");

    fireEvent.change(within(dialog).getByLabelText("Directory:"), {target: {value: "/var/backups"}});
    fireEvent.change(within(dialog).getByLabelText("Backup name:"), {target: {value: "nightly.zip"}});
    fireEvent.click(within(dialog).getByRole("button", {name: "Save"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("GetBackupArchive",
        {directory: "/var/backups", name: "nightly.zip"}));
    await waitFor(() => expect(screen.queryByRole("dialog")).not.toBeInTheDocument());
    expect(errorWindow).not.toHaveBeenCalled();
});

test("offers the generated template name and default directory", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((operation, payload) => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        if (operation === "GetTemplateArchive") {
            return Promise.resolve({
                result: {success: true},
                file_name: payload.name,
                file_path: payload.directory + "/" + payload.name,
                size_bytes: 12,
                content: ""
            });
        }
        return Promise.reject(new Error("unexpected " + operation));
    });

    render(<BackupScreen/>);
    const dialog = await openDialog("Make template", "Make template");
    expect(within(dialog).getByLabelText("Directory:")).toHaveValue("/srv/backups/xmq");
    expect(within(dialog).getByLabelText("Template name:")).toHaveValue("xmq-template-node-a-20261227.zip");

    fireEvent.click(within(dialog).getByRole("button", {name: "Save"}));
    await waitFor(() => expect(api).toHaveBeenCalledWith("GetTemplateArchive",
        {directory: "/srv/backups/xmq", name: "xmq-template-node-a-20261227.zip"}));
    await waitFor(() => expect(screen.queryByRole("dialog")).not.toBeInTheDocument());
});

test("validates the directory before calling the server", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    const dialog = await openDialog("Make backup", "Make backup");
    fireEvent.change(within(dialog).getByLabelText("Directory:"), {target: {value: "   "}});
    fireEvent.click(within(dialog).getByRole("button", {name: "Save"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Enter a directory for the archive.", "Make backup"));
    expect(api).not.toHaveBeenCalledWith("GetBackupArchive", expect.anything());
    expect(screen.getByRole("dialog", {name: "Make backup"})).toBeInTheDocument();
});

test("reports a server refusal and keeps the dialog open", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        return Promise.resolve({
            result: {success: false, description: "Cannot create archive directory /root/backups"}
        });
    });

    render(<BackupScreen/>);
    const dialog = await openDialog("Make backup", "Make backup");
    fireEvent.click(within(dialog).getByRole("button", {name: "Save"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Can't save the backup: Cannot create archive directory /root/backups"));
    expect(screen.getByRole("dialog", {name: "Make backup"})).toBeInTheDocument();
});

test("cancelling the dialog does not call the server", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    const dialog = await openDialog("Make template", "Make template");
    fireEvent.click(within(dialog).getByRole("button", {name: "Cancel"}));

    await waitFor(() => expect(screen.queryByRole("dialog")).not.toBeInTheDocument());
    expect(api).not.toHaveBeenCalledWith("GetTemplateArchive", expect.anything());
});

test("restores a chosen backup with the selected data mode", async () => {
    confirmationWindow.mockResolvedValue(true);
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((operation, payload) => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        if (operation === "RestoreBackup") {
            return Promise.resolve({result: {success: true}, message: "Backup restored (data mode: restore)."});
        }
        return Promise.reject(new Error("unexpected " + operation));
    });

    render(<BackupScreen/>);
    await waitFor(() => expect(screen.getByRole("button", {name: "Make backup"})).not.toBeDisabled());
    const bytes = new Uint8Array([0x50, 0x4b, 0x03, 0x04]);
    const file = new File([bytes], "xmq-backup-node-a-20261227-11-15.zip", {type: "application/zip"});
    fireEvent.change(screen.getByLabelText("Backup file:"), {target: {files: [file]}});
    fireEvent.change(screen.getByLabelText("Data:"), {target: {value: "restore"}});
    fireEvent.click(screen.getByRole("button", {name: "Restore backup"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("RestoreBackup", {
        content: "UEsDBA==",
        data_mode: "restore"
    }));
    await waitFor(() => expect(screen.getByText("Backup restored (data mode: restore).")).toBeInTheDocument());
    expect(confirmationWindow).toHaveBeenCalled();
    expect(errorWindow).not.toHaveBeenCalled();
});

test("does not restore when confirmation is cancelled", async () => {
    confirmationWindow.mockResolvedValue(false);
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    await waitFor(() => expect(screen.getByRole("button", {name: "Make backup"})).not.toBeDisabled());
    const file = new File([new Uint8Array([0x50, 0x4b, 0x03, 0x04])], "xmq-backup-node-a.zip", {type: "application/zip"});
    fireEvent.change(screen.getByLabelText("Backup file:"), {target: {files: [file]}});
    fireEvent.click(screen.getByRole("button", {name: "Restore backup"}));

    await waitFor(() => expect(confirmationWindow).toHaveBeenCalled());
    expect(api).not.toHaveBeenCalledWith("RestoreBackup", expect.anything());
});
