import React from "react";
import {fireEvent, render, screen} from "@testing-library/react";
import DialogWindow from "./DialogWindow";

test("The subject list adds a group and a user and removes them by name", () => {
    render(<DialogWindow
        windowTitle="Add New Rule"
        fields={[{
            headerName: "Applies to", field: "group",
            context: {inputType: "subjects", options: {groups: ["operators", "water"], users: ["alice"]}}
        }]}
        values={{}}
        onSubmit={() => {}}
        closeModal={() => {}}/>);

    expect(screen.getByText("No users or groups yet.")).toBeInTheDocument();
    expect(screen.getByText("Remove")).toBeDisabled();

    // The add buttons open a dialog whose combo box contains only names that exist: a name that
    // does not cannot be entered, which is the point of not using a free text field.
    fireEvent.click(screen.getByText("Add Group"));
    fireEvent.change(screen.getByRole("combobox"), {target: {value: "water"}});
    // The outer dialog has Ok too; the picker is the first of the two in the document.
    fireEvent.click(screen.getAllByText("Ok")[0]);
    fireEvent.click(screen.getByText("Add User"));
    fireEvent.change(screen.getByRole("combobox"), {target: {value: "user:alice"}});
    fireEvent.click(screen.getAllByText("Ok")[0]);

    // A group is shown with a prefix so it cannot be mistaken for a username.
    expect(screen.getByText("group:water")).toBeInTheDocument();
    expect(screen.getByText("user:alice")).toBeInTheDocument();

    // Remove acts on the entry selected in the list, so one subject can go without disturbing the
    // others.
    fireEvent.click(screen.getByText("group:water"));
    fireEvent.click(screen.getByText("Remove"));
    expect(screen.queryByText("group:water")).toBeNull();
    expect(screen.getByText("user:alice")).toBeInTheDocument();
});

test("The combo box stores the bare group name and shows it with its prefix", () => {
    render(<DialogWindow
        windowTitle="Add New Rule"
        fields={[{
            headerName: "Applies to", field: "group",
            context: {inputType: "subjects", options: {groups: ["Administrators"], users: []}}
        }]}
        values={{}}
        onSubmit={() => {}}
        closeModal={() => {}}/>);

    fireEvent.click(screen.getByText("Add Group"));
    fireEvent.change(screen.getByRole("combobox"), {target: {value: "Administrators"}});
    fireEvent.click(screen.getAllByText("Ok")[0]);
    expect(screen.getByText("group:Administrators")).toBeInTheDocument();
});

test("A name that does not exist is not offered at all", () => {
    render(<DialogWindow
        windowTitle="Add New Rule"
        fields={[{
            headerName: "Applies to", field: "group",
            context: {inputType: "subjects", options: {groups: ["operators"], users: ["alice"]}}
        }]}
        values={{}}
        onSubmit={() => {}}
        closeModal={() => {}}/>);

    fireEvent.click(screen.getByText("Add Group"));
    const groups = screen.getByRole("combobox");
    // Only the placeholder and the names that exist: "missing" has nothing to select.
    expect(Array.from(groups.options).map(option => option.value)).toEqual(["", "operators"]);
    expect(screen.queryByText("group:missing")).toBeNull();
    // Ok cannot be pressed before a name has been chosen.
    expect(screen.getAllByText("Ok")[0]).toBeDisabled();

    fireEvent.change(groups, {target: {value: "operators"}});
    fireEvent.click(screen.getAllByText("Ok")[0]);
    expect(screen.getByText("group:operators")).toBeInTheDocument();

    fireEvent.click(screen.getByText("Add User"));
    const users = screen.getByRole("combobox");
    expect(Array.from(users.options).map(option => option.value)).toEqual(["", "user:alice"]);
    fireEvent.change(users, {target: {value: "user:alice"}});
    fireEvent.click(screen.getAllByText("Ok")[0]);
    expect(screen.getByText("user:alice")).toBeInTheDocument();
});

test("A new user dialog opens empty and does not invite browser credential autofill", () => {
    const {container} = render(<DialogWindow
        windowTitle="Add New User"
        fields={[
            {headerName: "Username", field: "username", context: {autoComplete: "off"}},
            {headerName: "Password", field: "password", context: {inputType: "password", autoComplete: "new-password"}},
            {headerName: "Enabled", field: "is_enabled", context: {inputType: "select", options: ["true", "false"]}}
        ]}
        values={{}}
        onSubmit={() => {}}
        closeModal={() => {}}/>);

    const username = container.querySelector('input[name="username"]');
    const password = container.querySelector('input[name="password"]');
    expect(username).toHaveValue("");
    expect(password).toHaveValue("");
    expect(username).toHaveAttribute("autocomplete", "off");
    expect(password).toHaveAttribute("autocomplete", "new-password");
    expect(container.querySelector("form")).toHaveAttribute("autocomplete", "off");
});

test("A field with a help key carries its own (?) button", () => {
    render(<DialogWindow
        windowTitle="Edit Listener"
        fields={[{
            headerName: "Certificate file", field: "certfile",
            context: {inputType: "text", helpKey: "listener.certfile"}
        }, {
            headerName: "Threads", field: "threads", helpKey: "listener.threads"
        }]}
        values={{certfile: "", threads: 4}}
        onSubmit={() => {}}
        closeModal={() => {}}/>);

    // Every input has a (?) button, as the input screens do: one per field, not one for the form.
    expect(screen.getAllByText("?")).toHaveLength(2);
    fireEvent.click(screen.getAllByText("?")[0]);
    expect(screen.getByText("Certificate file")).toBeInTheDocument();
});

test("A refused value keeps the dialog open so it can be corrected", () => {
    const onSubmit = jest.fn();
    const closeModal = jest.fn();
    render(<DialogWindow
        windowTitle="Edit Rule"
        fields={[{headerName: "Topic filter", field: "filter"}]}
        values={{filter: "//s/#"}}
        validate={values => values.filter === "//s/#" ? "Not a valid topic filter." : null}
        onSubmit={onSubmit}
        closeModal={closeModal}/>);

    fireEvent.click(screen.getByText("Ok"));
    expect(screen.getByText("Not a valid topic filter.")).toBeInTheDocument();
    expect(onSubmit).not.toHaveBeenCalled();
    expect(closeModal).not.toHaveBeenCalled();
    const filter = screen.getByRole("textbox");
    expect(filter).toHaveValue("//s/#");

    // Correcting the value clears the refusal; the same Ok then saves and closes.
    fireEvent.change(filter, {target: {value: "s/#"}});
    expect(screen.queryByText("Not a valid topic filter.")).toBeNull();
    fireEvent.click(screen.getByText("Ok"));
    expect(onSubmit).toHaveBeenCalledTimes(1);
    expect(closeModal).toHaveBeenCalledTimes(1);
});

test("A field shown only under one value of another appears and disappears with it", () => {
    render(<DialogWindow
        windowTitle="Add New Listener"
        fields={[{
            headerName: "Port", field: "port",
            context: {inputType: "integer", visibleWhen: {field: "socket_domain", value: "TCP"}}
        }, {
            headerName: "Socket path", field: "path",
            context: {inputType: "text", visibleWhen: {field: "socket_domain", value: "Local socket"}}
        }, {
            headerName: "Socket domain", field: "socket_domain",
            context: {inputType: "select", options: ["TCP", "Local socket"], default: "TCP"}
        }]}
        values={{}}
        onSubmit={() => {}}
        closeModal={() => {}}/>);

    // A new listener opens on TCP: the port is on screen, the socket path is not.
    expect(screen.getByRole("spinbutton")).toBeInTheDocument();
    expect(screen.queryByRole("textbox")).not.toBeInTheDocument();

    // Choosing Local socket swaps the two fields, and back.
    fireEvent.change(screen.getByRole("combobox"), {target: {value: "Local socket"}});
    expect(screen.queryByRole("spinbutton")).not.toBeInTheDocument();
    expect(screen.getByRole("textbox")).toBeInTheDocument();

    fireEvent.change(screen.getByRole("combobox"), {target: {value: "TCP"}});
    expect(screen.getByRole("spinbutton")).toBeInTheDocument();
    expect(screen.queryByRole("textbox")).not.toBeInTheDocument();
});
