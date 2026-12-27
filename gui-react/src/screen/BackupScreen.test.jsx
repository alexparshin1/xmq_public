import React from "react";
import {fireEvent, render, screen, waitFor, within} from "@testing-library/react";
import BackupScreen from "./BackupScreen";
import ControlAPI from "../ControlAPI";
import {errorWindow, informationWindow} from "../components/MessageWindow";

jest.mock("../components/MessageWindow", () => ({
    errorWindow: jest.fn(), confirmationWindow: jest.fn(), informationWindow: jest.fn()
}));

function defaultReply()
{
    return {
        result: {success: true},
        directory: "/srv/backups/xmq",
        backup_name: "xmq-backup-node-a-20261227.zip",
        template_name: "xmq-template-node-a-20261227.zip",
        backup_files: ["xmq-backup-node-a-20261227-11-15.zip"]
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
    expect(informationWindow).toHaveBeenCalledWith("Backup operation completed.", "Information");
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
    expect(informationWindow).toHaveBeenCalledWith("Template operation completed.", "Information");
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

test("shows Backup and Restore title, Backup and Restore tabs, and action descriptions beside the buttons", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    expect(screen.getByText("Backup and Restore")).toBeInTheDocument();
    expect(screen.getByRole("tab", {name: "Backup"})).toHaveAttribute("aria-selected", "true");
    expect(screen.getByRole("tab", {name: "Restore"})).toHaveAttribute("aria-selected", "false");

    await waitFor(() => expect(screen.getByRole("button", {name: "Make backup"})).not.toBeDisabled());
    const backupButton = screen.getByRole("button", {name: "Make backup"});
    const backupDescription = screen.getByText(/Writes a full restorable backup archive on the XMQ host/);
    expect(backupButton.compareDocumentPosition(backupDescription) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    const templateButton = screen.getByRole("button", {name: "Make template"});
    const templateDescription = screen.getByText(/Writes a sanitized standalone deployment template/);
    expect(templateButton.compareDocumentPosition(templateDescription) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();

    fireEvent.click(screen.getByRole("tab", {name: "Restore"}));
    expect(screen.getByRole("tab", {name: "Restore"})).toHaveAttribute("aria-selected", "true");
    const restoreButton = screen.getByRole("button", {name: "Restore"});
    const restoreDescription = screen.getByText(/Restores the node.s configuration from a backup archive/);
    expect(restoreButton.compareDocumentPosition(restoreDescription) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy();
    expect(screen.queryByRole("button", {name: "Make backup"})).not.toBeInTheDocument();
});

test("Restore opens a server-path dialog showing mode, file path and confirmation text", async () => {
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((operation, payload) => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve({
                ...defaultReply(),
                directory: payload.directory || "/srv/backups/xmq",
                backup_files: ["xmq-backup-node-a-20261227-11-15.zip"]
            });
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    await waitFor(() => expect(screen.getByRole("tab", {name: "Backup"})).toBeInTheDocument());
    fireEvent.click(screen.getByRole("tab", {name: "Restore"}));
    fireEvent.click(screen.getByRole("button", {name: "Restore"}));

    const dialog = screen.getByRole("dialog", {name: "Restore backup"});
    expect(within(dialog).getByLabelText("Directory:")).toHaveValue("/srv/backups/xmq");
    const backupFile = within(dialog).getByLabelText("Backup file:");
    expect(backupFile).toHaveAttribute("type", "text");
    await waitFor(() => expect(backupFile).toHaveValue("xmq-backup-node-a-20261227-11-15.zip"));
    expect(within(dialog).getByText("File path:")).toBeInTheDocument();
    await waitFor(() => expect(within(dialog).getByText("/srv/backups/xmq/xmq-backup-node-a-20261227-11-15.zip")).toBeInTheDocument());
    expect(within(dialog).getByLabelText("Data mode:")).toHaveValue("preserve");
    expect(within(dialog).getByText("The current system configuration would be replaced by the backup configuration.")).toBeInTheDocument();
    expect(within(dialog).getByRole("button", {name: "Ok"})).toBeInTheDocument();
    expect(within(dialog).getByRole("button", {name: "Cancel"})).toBeInTheDocument();
});

test("restores a backup file on the host with the selected data mode from the confirmation dialog", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation((operation) => {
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
    fireEvent.click(screen.getByRole("tab", {name: "Restore"}));
    fireEvent.click(screen.getByRole("button", {name: "Restore"}));

    const dialog = screen.getByRole("dialog", {name: "Restore backup"});
    const fileName = "xmq-backup-node-a-20261227-11-15.zip";
    fireEvent.change(within(dialog).getByLabelText("Backup file:"), {target: {value: fileName}});
    fireEvent.change(within(dialog).getByLabelText("Data mode:"), {target: {value: "restore"}});
    fireEvent.click(within(dialog).getByRole("button", {name: "Ok"}));

    await waitFor(() => expect(api).toHaveBeenCalledWith("RestoreBackup", {
        directory: "/srv/backups/xmq",
        name: fileName,
        data_mode: "restore"
    }));
    await waitFor(() => expect(screen.queryByRole("dialog")).not.toBeInTheDocument());
    await waitFor(() => expect(screen.getByText("Backup restored (data mode: restore).")).toBeInTheDocument());
    expect(errorWindow).not.toHaveBeenCalled();
});

test("does not restore when the confirmation dialog is cancelled", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve(defaultReply());
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    await waitFor(() => expect(screen.getByRole("button", {name: "Make backup"})).not.toBeDisabled());
    fireEvent.click(screen.getByRole("tab", {name: "Restore"}));
    fireEvent.click(screen.getByRole("button", {name: "Restore"}));
    const dialog = screen.getByRole("dialog", {name: "Restore backup"});
    fireEvent.click(within(dialog).getByRole("button", {name: "Cancel"}));

    await waitFor(() => expect(screen.queryByRole("dialog")).not.toBeInTheDocument());
    expect(api).not.toHaveBeenCalledWith("RestoreBackup", expect.anything());
});

test("refuses Restore Ok without a backup file name", async () => {
    const api = jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            return Promise.resolve({...defaultReply(), backup_files: []});
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    await waitFor(() => expect(screen.getByRole("button", {name: "Make backup"})).not.toBeDisabled());
    fireEvent.click(screen.getByRole("tab", {name: "Restore"}));
    fireEvent.click(screen.getByRole("button", {name: "Restore"}));
    const dialog = screen.getByRole("dialog", {name: "Restore backup"});
    fireEvent.change(within(dialog).getByLabelText("Backup file:"), {target: {value: "   "}});
    fireEvent.click(within(dialog).getByRole("button", {name: "Ok"}));

    await waitFor(() => expect(errorWindow).toHaveBeenCalledWith(
        "Enter a backup archive file name.", "Restore backup"));
    expect(api).not.toHaveBeenCalledWith("RestoreBackup", expect.anything());
    expect(screen.getByRole("dialog", {name: "Restore backup"})).toBeInTheDocument();
});

test("refreshes the generated backup name each time the dialog is opened", async () => {
    let defaultsCall = 0;
    jest.spyOn(ControlAPI, "asyncMakeAPICall").mockImplementation(operation => {
        if (operation === "GetBackupDefaults") {
            defaultsCall++;
            return Promise.resolve({
                result: {success: true},
                directory: "/srv/backups/xmq",
                backup_name: defaultsCall === 1
                    ? "xmq-backup-node-a-2026-12-27-15-09.zip"
                    : "xmq-backup-node-a-2026-12-27-15-26.zip",
                template_name: "xmq-template-node-a-2026-12-27-15-26.zip"
            });
        }
        return Promise.resolve(null);
    });

    render(<BackupScreen/>);
    await waitFor(() => expect(screen.getByRole("button", {name: "Make backup"})).not.toBeDisabled());
    fireEvent.click(screen.getByRole("button", {name: "Make backup"}));
    const dialog = screen.getByRole("dialog", {name: "Make backup"});
    await waitFor(() => expect(within(dialog).getByLabelText("Backup name:"))
        .toHaveValue("xmq-backup-node-a-2026-12-27-15-26.zip"));
});
